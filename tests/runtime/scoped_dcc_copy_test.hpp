#pragma once

#include "scoped_dcc_copy.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace {
void verify_dcc_copy(auto check, auto reject) {
    using namespace ps5::runtime::live_profile;
    ScopedCopyShader shader{};
    shader.array = true;
    shader.constants = 0x800000;
    shader.destination = shader.constants + 44; // unused final uniform overlaps the table
    shader.source = {0x10000,0xc2200000,0x3fc03f,0x91b003ac,0,0x700080,0x6b0000,0x300};
    shader.grid = {32,32,1};
    std::array<uint32_t,8> dst{0x20000,0xc2200000,0x3fc03f,0xd1b003ac,5,0x700080,0x6b0000,0x400};
    std::array<uint32_t,12> c{0,0,5,0,0,0,0,0,256,256,1,dst[0]};
    auto plan = [&] { return plan_dcc_copy(shader, c, dst); };
    const auto op = plan();
    constexpr size_t mip = 2 * 65536, slice = mip + 256 * 256 * 4;
    check(op.source.color.bytes == slice && op.target.color.bytes == 6 * slice &&
          op.source.keys.bytes == slice / 256 && op.target.keys.bytes == 6 * slice / 256);
    std::vector<uint8_t> input(slice, 0x39), output(6 * slice, 0x88);
    std::vector<uint8_t> in_keys(slice / 256, 0xff), out_keys(output.size() / 256, 0xff);
    auto run = [&] { apply_dcc_copy(op, input, in_keys, output, out_keys); };

    // Layer five flips address bits 11 and 9. Confirm both ends of mip zero
    // and every byte of the preceding layers and shared mip tail.
    constexpr size_t start = 5 * slice + mip, flip = 0xa00;
    input[mip] = 0x71;
    input.back() = 0x72;
    run();
    check(output[start + flip] == 0x71 && output[(output.size()-1) ^ flip] == 0x72 &&
          output[start] == 0x39 &&
          std::all_of(output.begin(), output.begin()+start, [](auto b) { return b == 0x88; }));

    // Resolve the prior ClearSingle backing before publishing all-FF keys.
    std::ranges::fill(out_keys, 0x10);
    std::ranges::fill(in_keys, 0);
    output[0] = 0x93;
    output[5 * slice] = 0x94;
    run();
    check(output[252] == 0x93 && output[256] == 0x88 && output[5 * slice+252] == 0x94 &&
          output[start] == 0 && output.back() == 0 &&
          std::ranges::all_of(out_keys, [](auto k) { return k == 0xff; }));
    std::ranges::fill(out_keys, 0);
    std::ranges::fill(in_keys, 0x10);
    input[mip+256] = 0x73;
    run();
    check(output[start-1] == 0 && output[start+flip+252] == 0x71 &&
          output[start+flip+508] == 0x73 && output[start+flip+509] == 0x39);

    auto malformed = op;
    malformed.layer = 6;
    reject([&] { apply_dcc_copy(malformed, input, in_keys, output, out_keys); });
    malformed = op;
    --malformed.mip_offset;
    reject([&] { apply_dcc_copy(malformed, input, in_keys, output, out_keys); });
    in_keys.back() = 0;
    reject(run);
    in_keys.back() = 0x10;
    out_keys.front() = 0;
    reject(run);
    std::ranges::fill(out_keys, 0x20);
    reject(run);
    std::ranges::fill(out_keys, 0xff);
    reject([&] { apply_dcc_copy(op, input, std::span(in_keys).first(in_keys.size()-1), output, out_keys); });
    reject([&] { apply_dcc_copy(op, input, in_keys, std::span(output).first(output.size()-1), out_keys); });

    for (auto* value : {&c[0], &c[2], &c[5], &c[8], &shader.grid[1], &dst[0]}) {
        ++*value;
        reject(plan);
        --*value;
    }
    shader.destination -= 4;
    reject(plan);
    shader.destination += 4;
    dst[6] ^= 1u << 21;
    reject(plan);
    dst[6] ^= 1u << 21;
    dst[5] -= 0x10; // incomplete mip chain
    reject(plan);
    dst[5] += 0x10;
    dst[7] = shader.source[7];
    reject(plan);
    dst[7] = 0x200; // keys alias color
    reject(plan);
    dst[7] = 0x400;
    for (uint32_t levels : {8u,10u}) {
        const uint32_t side = 1u << (levels-1);
        dst[2] = shader.source[2] = ((side-1) << 14) | ((side-1) >> 2);
        dst[5] = shader.source[5] = 0x700000 | ((levels-1) << 4);
        shader.grid = {side/8,side/8,1};
        c[8] = c[9] = side;
        c[2] = dst[4] = 1;
        const auto varied = plan();
        const size_t expected = (side == 128 ? 2 : 22) * 65536;
        check(varied.source.color.bytes == expected && varied.target.color.bytes == 2 * expected);
        if (side == 128) {
            dst[4] = c[2] = 8;
            const auto high = plan();
            std::vector<uint8_t> colors(high.target.color.bytes), keys(high.target.keys.bytes,0xff);
            std::vector<uint8_t> raw(expected), codes(expected/256,0xff);
            raw[65536] = 0x48;
            apply_dcc_copy(high, raw, codes, colors, keys);
            check(colors[8*expected + 65536 + 256] == 0x48);
        }
    }
    dst[4] = 2; // Three complete 512x512 chains exceed 4 MiB.
    shader.dispatch_offset = 77;
    try { (void)plan(); check(false); }
    catch (const ps5::gpu::Error& e) {
        check(std::string_view(e.reason) == "scoped_copy_plane_limit" && !e.address &&
              e.offset == 77 && e.bytes == 3*22*65536 && std::string_view(e.stage) == "dcc_target_color");
    }
    dst[4] = 1;
    const auto keys = plan().target.keys;
    shader.destination = keys.address + keys.bytes - 4;
    reject(plan);
}
}
