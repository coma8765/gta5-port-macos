#pragma once
#include "runtime/agc_shaders.hpp"

#include <stdexcept>

inline void test_agc_shaders() {
    using namespace ps5;
    using Shader = services::Shader;
    auto engine = cpu::unicorn();
    Shader shaders;
    constexpr uint64_t gs = 0x20000, ps = 0x30000, slot = 0x40000;
    constexpr uint64_t a = 0x123456780000, b = 0x234567890000;
    for (auto address : {gs, ps, a, b}) {
        engine->map(address, 16384, 6);
        engine->protect_data(address, 16384, 6);
    }
    engine->map(slot, 4096, 6);
    auto create = [&](uint64_t header, uint64_t code, uint32_t reg, uint32_t entry) {
        std::array<uint8_t, 376> image{};
        auto put = [&](size_t offset, auto value) {
            std::memcpy(image.data() + offset, &value, sizeof(value));
        };
        put(0, 0x34333231u);
        put(4, 0x18u);
        put(8, uint64_t{88});   // User data starts at 96.
        put(32, uint64_t{120}); // SH starts at 152.
        put(64, reg == 0x20c ? 304u : reg == 8 ? 368u : 376u);
        put(68, reg == 8 ? 400u : 800u);
        image[90] = reg == 0x20c ? 0 : reg == 8 ? 1 : reg == 0x108 ? 7 : 2;
        image[92] = 2;
        put(152, Shader::ProgramPair{reg, entry, reg + 1, 0xcafe0000});
        engine->write(header, image);
        auto mapped = [&](auto base, auto size) { return engine->gpu_readable(base, size); };
        if (reg == 0x20c)
            shaders.create_embedded(engine->memory(), slot, header, code, {304, 800}, 0, mapped);
        else
            shaders.create(engine->memory(), slot, header, code, mapped);
        return Shader::ProgramPair{reg, uint32_t((code >> 8) + entry), reg + 1,
                                   0xcafe0000u | uint32_t(code >> 40)};
    };
    const auto g = create(gs, a, 0xc8, 0);
    const auto p = create(ps, b, 8, 1);
    const auto q = create(ps + 512, b, 8, 0); // Different entry, shared code.
    engine->write(b, std::array<uint8_t, 1>{17});
    engine->write(b + 399, std::array<uint8_t, 1>{29});
    const std::array lists{g, p, q, p};
    const auto bytes = std::bit_cast<std::array<uint8_t, sizeof(lists)>>(lists);
    const std::array tables{gpu::BufferRange{0x50000, bytes.size()}};
    gpu::SubmissionCapture initial{gpu::Origin::generated, 1, 1, 0x1000};
    initial.commands = {0x60000, {0xc0036300, 0x50000, 0, 0x80000000, 8}};
    initial.resources.push_back({0x50000, {bytes.begin(), bytes.end()}});
    auto capture = initial;
    if (!runtime::capture_agc_shaders(*engine, shaders, capture, tables) ||
        capture.resources.size() != 6 || !capture.vertex.words.empty() || !capture.fragment.words.empty())
        throw std::runtime_error("wrong shader capture");
    gpu::validate_submission(capture);
    auto verify = [&](uint64_t address, size_t length) {
        const auto it = std::ranges::find(capture.resources, address, &gpu::Resource::address);
        std::vector<uint8_t> expected(length);
        engine->read(address, expected);
        if (it == capture.resources.end() || it->bytes != expected)
            throw std::runtime_error("wrong shader extent or bytes");
    };
    verify(gs, 376);
    verify(ps, 368);
    verify(ps + 512, 368);
    verify(a, 800);
    verify(b, 400);

    auto reject = [&](const Shader& owner, const gpu::SubmissionCapture& before) {
        auto candidate = before;
        if (runtime::capture_agc_shaders(*engine, owner, candidate, tables) || candidate != before)
            throw std::runtime_error("invalid or partial shader capture");
    };
    reject(Shader{}, initial);
    auto split_programs = [&](size_t cut, bool valid) {
        auto candidate = initial;
        candidate.resources = {{0x50000, {bytes.begin(), bytes.begin() + cut}},
                               {0x50000 + cut, {bytes.begin() + cut, bytes.end()}}};
        const std::array parts{gpu::BufferRange{0x50000, cut},
                               gpu::BufferRange{0x50000 + cut, bytes.size() - cut}};
        candidate.commands.words = {
            0xc0036300, 0x50000, 0, 0x80000000, uint32_t(cut / 8),
            0xc0012d00, 6, 2,
            0xc0036300, uint32_t(0x50000 + cut), 0, 0x80000000, uint32_t((bytes.size() - cut) / 8)};
        const auto before = candidate;
        if (runtime::capture_agc_shaders(*engine, shaders, candidate, parts) != valid ||
            (!valid && candidate != before) || (valid && candidate.resources.size() != 7))
            throw std::runtime_error("shader programs crossed register packet boundary");
        if (!valid) return;
        if (gpu::decode_submission(gpu::encode_submission(candidate)) != candidate)
            throw std::runtime_error("restarted shader snapshot did not round trip");
        for (auto wrong : {std::array{parts[1], parts[0]}, std::array{parts[0], parts[0]}}) {
            auto copy = before;
            if (runtime::capture_agc_shaders(*engine, shaders, copy, wrong) || copy != before)
                throw std::runtime_error("out-of-order shader snapshots accepted");
        }
    };
    split_programs(32, true);
    split_programs(24, false);
    // A known pixel program cannot hide an unresolved program in another stage.
    // Replace the final duplicate with each previously skipped register pair.
    for (auto reg : {0x108u, 0x88u, 0x148u, 0x20cu}) {
        auto mixed = initial;
        auto* last = mixed.resources[0].bytes.data() + 3 * sizeof(Shader::ProgramPair);
        const Shader::ProgramPair unknown{reg, p[1], reg + 1, p[3]};
        std::memcpy(last, unknown.data(), sizeof(unknown));
        reject(shaders, mixed);
        std::memset(last, 0, 8); // Orphaned HI after an ordinary register.
        reject(shaders, mixed);
    }
    const auto extra = create(gs + 512, a + 1024, 0x108, 0);
    auto mixed = initial;
    std::memcpy(mixed.resources[0].bytes.data() + 3 * sizeof(extra), extra.data(), sizeof(extra));
    capture = mixed;
    if (!runtime::capture_agc_shaders(*engine, shaders, capture, tables) || capture.resources.size() != 8)
        throw std::runtime_error("omitted a verified mixed-stage program");
    verify(gs + 512, 376);
    verify(a + 1024, 800);
    for (auto offset : {4, 8, 15}) { // Unknown LO, nonconsecutive pair, changed HI flags.
        auto invalid = initial;
        invalid.resources[0].bytes[offset] ^= 1;
        reject(shaders, invalid);
    }
    // The compute program is embedded, has a nonzero entry offset, and
    // shares no SH table entries with the graphics shaders.
    constexpr auto cs = gs + 1024, program = a + 2048;
    const auto c = create(cs, program, 0x20c, 1);
    engine->write(program, std::array<uint8_t, 1>{81});
    engine->write(program + 799, std::array<uint8_t, 1>{94});
    auto compute = initial;
    auto& stream = compute.commands.words;
    // Opaque data includes a fake binding and dispatch, neither executable.
    stream.insert(stream.end(), {0xc0041000, 0xc0027600, 0x20c, 0, 0, 0xc0031500});
    const auto start = stream.size();
    for (unsigned i = 0; i < 2; ++i) {
        stream.insert(stream.end(), {0xc0027600, 0x20c, c[1], c[3],
                                     0xc0017600, 0x212, 11, 0xc0031500, 17, 1, 1, 0x61});
    }
    capture = compute;
    if (!runtime::capture_agc_shaders(*engine, shaders, capture, tables) ||
        capture.resources.size() != 8 || !capture.vertex.words.empty() || !capture.fragment.words.empty())
        throw std::runtime_error("missing or duplicated direct compute program");
    gpu::validate_submission(capture);
    verify(cs, 304);
    verify(program, 800);
    for (auto offset : {0, 1, 2, 3}) {
        auto invalid = compute;
        invalid.commands.words[start + offset] ^= 1;
        reject(shaders, invalid);
    }
    for (uint32_t reg : {8u, 9u, 0xc7u}) {
        auto stale = compute;
        stale.commands.words.insert(stale.commands.words.end(), {0xc0027600, reg, 1, 2});
        reject(shaders, stale);
    }
    auto invalid = compute;
    invalid.commands.words[start + 3] ^= 0x10000; // Preserve address, alter HI flags.
    reject(shaders, invalid);
    invalid = compute;
    invalid.commands.words[start + 1] = 0x20b; // LO without HI.
    reject(shaders, invalid);
    invalid.commands.words[start + 1] = 0x240; // User data cannot bind a dispatch.
    reject(shaders, invalid);
    invalid = compute;
    invalid.commands.words.pop_back();
    reject(shaders, invalid);
    engine->write(cs + 303, std::array<uint8_t, 1>{1});
    reject(shaders, compute);
    engine->write(cs + 303, std::array<uint8_t, 1>{0});

    auto overlap = initial;
    overlap.commands.address = b;
    reject(shaders, overlap);
    engine->write(gs + 375, std::array<uint8_t, 1>{1});
    reject(shaders, initial);
    engine->write(gs + 375, std::array<uint8_t, 1>{0});
    create(ps + 1024, b, 8, 1); // Ambiguous header and program pair.
    reject(shaders, initial);
}
