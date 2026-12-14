#pragma once
#include "runtime/agc_tables.hpp"

#include <stdexcept>

inline void test_agc_tables() {
    using namespace ps5;
    constexpr uint64_t base = 0x100020000ull, end = base + 32768;
    constexpr uint64_t cx = end - 4096, sh = end - 8192, uc = end - 12288;
    auto engine = cpu::unicorn();
    engine->map(base, 32768, 6);
    engine->protect_data(base, 16384, 6);
    gpu::SubmissionCapture original{gpu::Origin::generated, 1, 1, 0x4000};
    original.commands = {base, {
        0xc0001200, 4,
        0xc0039f00, uint32_t(cx), 1, 0x80000000, 1,
        0xc0036300, uint32_t(sh), 1, 0x80000000, 2,
        0xc0036400, uint32_t(uc), 1, 0x80000000, 512,
        0xc0036300, uint32_t(sh), 1, 0x80000000, 2,
        0xc004105c, 1, 0, 1, 0xc0039f00, 0 // Opaque flip payload, not a table.
    }};
    auto reject = [&](gpu::SubmissionCapture capture, uint64_t begin, uint64_t top) {
        const auto before = capture;
        std::vector<gpu::BufferRange> shaders{{0x1111, 7}};
        if (runtime::capture_agc_tables(*engine, capture, begin, top, &shaders) ||
            capture != before || shaders.size() != 1 || shaders[0].address != 0x1111 || shaders[0].bytes != 7)
            throw std::runtime_error("unsupported table capture changed the original snapshot");
    };
    reject(original, uc, end); // CPU-only tables.
    engine->protect_data(base + 16384, 16384, 6);
    reject(original, uc + 4, end);
    reject(original, base + 4, end); // Tail overlaps the submitted words.
    reject(original, uc, end - 4);
    reject(original, end, uc);
    for (auto [index, word] : std::array<std::array<uint32_t, 2>, 11>{{
             {2, 0xc0039f01}, {7, 0xc0026300}, {8, uint32_t(cx)}, {9, 0},
             {10, 0}, {11, 0}, {13, uint32_t(uc + 4)}, {16, 513},
             {21, 1}, {22, 0xc005105c}, {22, 0x80000000}}}) {
        auto bad = original;
        bad.commands.words[index] = word;
        reject(bad, uc, end);
    }
    const std::vector<uint8_t> context(8, 0x42), shader(16, 0x51), config(4096, 0x67);
    engine->write(cx, context);
    engine->write(sh, shader);
    engine->write(uc, config);
    auto capture = original;
    std::vector<gpu::BufferRange> shaders;
    if (!runtime::capture_agc_tables(*engine, capture, uc, end, &shaders) ||
        shaders.size() != 1 || shaders[0].address != sh || shaders[0].bytes != shader.size())
        throw std::runtime_error("missing indirect shader range");
    engine->write(sh, std::array<uint8_t, 1>{0}); // Snapshots must survive guest reuse.
    original.resources = {{cx, context}, {sh, shader}, {uc, config}};
    if (capture != original || gpu::decode_submission(gpu::encode_submission(capture)) != original)
        throw std::runtime_error("wrong indirect table extents or contents");
    reject(capture, uc, end); // Only command-only snapshots may be extended.
}
