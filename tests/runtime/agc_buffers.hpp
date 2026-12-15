#pragma once
#include "runtime/agc_buffers.hpp"
#include "gpu/buffer_view.hpp"

inline void test_agc_buffers() {
    using namespace ps5;
    using namespace ps5::gpu;
    auto engine = cpu::unicorn();
    services::Shader shaders;
    constexpr Address page = 16384, slot = 0x10000, header = 0x20000;
    constexpr Address program = 0x123400000000, entry = program + 256;
    constexpr Address src = 0x100010010, dst = 0x200020020, dcb = 0x300030000;
    constexpr Address top = dcb + 2 * page, tail = top - 12288, sh = top - 8192;
    for (auto base : {header, program, src - 16, dst - 32, dcb, dcb + page}) {
        engine->map(base, page, 6);
        if (base != dst - 32) engine->protect_data(base, page, 6);
    }
    engine->map(slot, 4096, 6);
    std::array<uint8_t, 304> image{};
    auto put = [&](size_t offset, auto value) {
        std::memcpy(image.data() + offset, &value, sizeof(value));
    };
    put(0, 0x34333231u);
    put(4, 0x18u);
    put(8, uint64_t{88});
    put(32, uint64_t{120});
    put(64, 304u);
    put(68, 288u);
    image[92] = 2;
    put(152, services::Shader::ProgramPair{0x20c, 1, 0x20d, 0});
    engine->write(header, image);
    shaders.create_embedded(engine->memory(), slot, header, program, {304, 288}, 0,
        [&](auto address, auto length){ return engine->gpu_readable(address, length); });

    // Indexed load, wait, XOR, store and end. Header and code are distinct
    // from the two mutable buffers, including the unused prefix before entry.
    std::array<Word, 8> code{0xe0302000, 0x80000100, 0xbf8c3f70, 0x3a0202ff, 42,
                             0xe0702000, 0x80010100, 0xbf810000};
    auto upload = [&]{ engine->write(entry, std::bit_cast<std::array<uint8_t, 32>>(code)); };
    upload();
    const std::vector<uint8_t> input(64, 0x19), original(32, 0x83);
    engine->write(src, input);
    engine->write(dst, original);
    const std::vector<Word> direct{
        0xc0037600, 0x207, 3, 1, 1,
        0xc0027600, 0x20c, Word(entry >> 8), Word(entry >> 40),
        0xc0027600, 0x212, 0, 16,
        0xc0087600, 0x240, Word(src), 0x100001, 4, 0x01014fac, Word(dst), 0x80002, 4, 0x01014fac,
        0xc0031500, 1, 1, 1, 0x41};
    auto capture = [&](const std::vector<Word>& words, bool registered = true) {
        SubmissionCapture result{Origin::live, 1, 1, 0x2000};
        result.commands = {dcb, words};
        engine->write(dcb, {reinterpret_cast<const uint8_t*>(words.data()), words.size() * 4});
        if (runtime::capture_agc_resources(*engine, shaders, result, tail, top) != registered)
            throw std::runtime_error("incorrect AGC shader capture status");
        if (result.commands.words != words || decode_submission(encode_submission(result)) != result)
            throw std::runtime_error("changed AGC command capture");
        return result.resources;
    };
    const auto before = capture(direct);
    if (before.size() != 2 || before[0].address != header || before[1].address != program)
        throw std::runtime_error("missing direct compute shader capture");
    // Source is readable, destination is still CPU-only. Neither buffer may be published.
    engine->protect_data(dst - 32, page, 6);
    auto expected = before;
    expected.push_back({src, input});
    expected.push_back({dst, original});
    if (capture(direct) != expected) throw std::runtime_error("wrong indexed resource capture");

    // Validate the existing indirect path with the source V# in SH table bytes.
    std::array<Word, 8> pairs{0x240, Word(src), 0x241, 0x100001, 0x242, 4, 0x243, 0x01014fac};
    const auto table = std::bit_cast<std::array<uint8_t, 32>>(pairs);
    engine->write(sh, table);
    auto indirect = direct;
    indirect.erase(indirect.begin() + 13, indirect.begin() + 19);
    indirect.insert(indirect.begin() + 13, {0xc0036300, Word(sh), 3, 0x80000000, 4, 0xc0047600, 0x244});
    auto full = expected;
    full.insert(full.begin(), Resource{sh, {table.begin(), table.end()}});
    if (capture(indirect) != full) throw std::runtime_error("wrong table-backed buffer capture");

    for (auto [index, value] : std::array<std::pair<size_t, Word>, 10>{{
        {2, 5}, {11, 1}, {12, 14}, {17, 0x40000}, {18, 0}, {19, Word(src)}, {21, 1},
        {22, 0x01014fad}, {24, 2}, {27, 0x61}
    }}) {
        auto invalid = direct;
        invalid[index] = value;
        if (index == 19) invalid[20] = 0x80001;
        if (capture(invalid) != before) throw std::runtime_error("partial or unsupported buffer capture");
    }
    for (auto alias : {dcb, sh, header, program, entry, src + 4, (Address{1} << 48) - 4}) {
        auto invalid = direct;
        invalid[19] = Word(alias);
        invalid[20] = 0x80000 | Word(alias >> 32);
        if (capture(invalid) != before) throw std::runtime_error("aliased AGC resource capture");
    }

    code[0] = 0xbf810000; // Do not interpret user SGPRs for an unsupported program.
    upload();
    auto unsupported = capture(indirect);
    if (unsupported.size() != 3 || unsupported[0] != full[0] || unsupported[1] != full[1] ||
        unsupported[2].address != program || unsupported[2].bytes == full[2].bytes)
        throw std::runtime_error("lost shader or captured unproven user data");
    engine->write(header + 303, std::array<uint8_t, 1>{1});
    if (capture(indirect, false) != std::vector<Resource>{full.front()})
        throw std::runtime_error("unregistered shader lost existing table");
    if (!capture(direct, false).empty()) throw std::runtime_error("accepted changed registration");
}
