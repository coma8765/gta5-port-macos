#pragma once
#include "profile.hpp"
#include "runtime/native_startup.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace ps5::runtime::live_profile {
// The image supplies both sections. Read the argument targets from immutable
// text and check the packed header and aligned code extents independently
// before the guest relocates any headers.
inline std::vector<PlatformCall> embedded_sites(cpu::Engine& engine, uint64_t bias, uint64_t main_sp) {
    static_assert(std::endian::native == std::endian::little);
    constexpr uint32_t slots = 0x2d77740, guard_offset = slots - 3, count = 62;
    constexpr uint32_t headers = 0x2254000, header_end = headers + 0x4c40;
    constexpr uint32_t programs = 0x225c000, program_end = programs + 0x69b0;
    constexpr uint32_t thunk = 0x22bd0;
    auto check = [](bool ok) {
        if (!ok) throw std::runtime_error("invalid_embedded_shader_profile");
    };
    check(bias <= UINT64_MAX - slots - count * 8 && main_sp >= 0x5d8);
    std::array<uint8_t, 1> flag{};
    check(engine.memory().read(bias + guard_offset, flag) == cpu::CopyResult::ok && !flag[0]);
    const auto sp = main_sp - 0x5d8;
    std::vector<PlatformCall> sites;
    sites.reserve(count);
    uint32_t header = headers, code = programs;
    for (uint32_t i = 0; i < count; ++i) {
        // The last four calls follow a short conditional branch instead of a near one.
        const uint32_t ret = i < 58 ? 0x397a4 + 34 * i : 0x39f54 + 30 * (i - 58);
        const uint32_t start = ret - (i ? 26 : 33);
        const uint32_t slot = slots + i * 8;
        std::array<uint8_t, 33> text{};
        engine.read(bias + start, std::span(text).first(ret - start));
        auto target = [&](size_t end, size_t displacement) {
            int32_t delta{};
            std::memcpy(&delta, text.data() + displacement, sizeof(delta));
            return int64_t(start) + int64_t(end) + delta;
        };
        auto lea = [&](size_t at, uint8_t modrm, uint32_t expected) {
            check(text[at] == 0x48 && text[at + 1] == 0x8d && text[at + 2] == modrm &&
                  target(at + 7, at + 3) == expected);
        };
        lea(0, 0x35, header);
        lea(7, 0x15, code);
        lea(14, 0x3d, slot);
        if (!i) check(text[21] == 0xc6 && text[22] == 0x05 && text[27] == 1 &&
                      target(28, 23) == guard_offset);
        const auto call = ret - start - 5;
        check(text[call] == 0xe8 && target(call + 5, call + 1) == thunk);

        const uint8_t type = i < 46 ? 0 : i == 46 ? 2 : 1;
        const uint32_t size = type == 1 ? 0x158 : type == 2 ? 0x160 : i == 4 ? 0x148 : 0x130;
        check(header <= header_end - size && code < program_end);
        std::array<uint8_t, 96> fixed{};
        check(engine.memory().read(bias + header, fixed) == cpu::CopyResult::ok);
        uint32_t header_bytes{}, code_bytes{};
        std::memcpy(&header_bytes, fixed.data() + 64, 4);
        std::memcpy(&code_bytes, fixed.data() + 68, 4);
        check(fixed[90] == type && header_bytes == size && code_bytes && !(code_bytes % 16) &&
              code_bytes <= program_end - code);
        PlatformCall site{Service::embedded_shader, user_trap + 92, bias + ret, sp,
                          bias + slot, bias + header, bias + code, bias + thunk};
        site.callers = PlatformCall::Callers{sp + 8, sp + 0x58, bias + 0x3d918, bias + 0x1d5c8};
        site.parent_return = bias + 0x1c8c4;
        site.embedded_header_bytes = header_bytes;
        site.embedded_code_bytes = code_bytes;
        site.embedded_type = type;
        sites.push_back(site);
        header += size;
        code += code_bytes;
        if (i + 1 < count) code = (code + 255u) & ~255u;
    }
    check(header == header_end && code == program_end);
    return sites;
}
}
