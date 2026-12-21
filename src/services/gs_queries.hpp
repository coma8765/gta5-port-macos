#pragma once

#include "ps5/cpu.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs 6122a08e libSceAgc.txt. AnyPS5 7251c7a8 libSceAgc/Shader/src/
// GsPrimPayload.cpp and GsOversubscription.cpp, ShaderConstants.hpp.
inline constexpr std::array<std::string_view, 2> gs_query_nids{"ICkECTBxrMw", "NKIzURsgV7I"};

namespace gs_detail {
// SceShaders.hpp guest layout. Do not cast guest addresses to host pointers.
struct Header {
    uint64_t prefix[3], cx, sh, specials;
    uint8_t fields[43], count, tail[4];
};
static_assert(sizeof(Header) == 96 && offsetof(Header, count) == 91);
struct Reg { uint32_t offset, value; };
static_assert(sizeof(Reg) == 8 && std::endian::native == std::endian::little);

template<class T>
T read(cpu::GuestMemory& mem, uint64_t address) {
    std::array<uint8_t, sizeof(T)> bytes;
    if (!address || address > UINT64_MAX - (sizeof(T) - 1) || mem.read(address, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("gs_query_read_denied");
    return std::bit_cast<T>(bytes);
}

inline Reg reg(cpu::GuestMemory& mem, uint64_t base, unsigned index) {
    const auto offset = index * sizeof(Reg);
    if (!base || base > UINT64_MAX - offset) throw std::runtime_error("invalid_gs_register_pointer");
    return read<Reg>(mem, base + offset);
}

inline std::array<uint32_t, 4> allocation(cpu::GuestMemory& mem, uint64_t shader, uint32_t budget, float factor) {
    std::array<uint32_t, 4> result{0x260, 0, 0x081, 0};
    if (!budget) return result;
    if (budget == UINT32_MAX) return {0x260, 0x7ff, 0x081, 0x7f0000};
    const auto h = read<Header>(mem, shader);
    const bool wave32 = read<std::array<uint32_t, 12>>(mem, h.specials)[3] & (1u << 22);
    std::array<Reg, UINT8_MAX> regs;
    for (unsigned i = 0; i < h.count; ++i) regs[i] = reg(mem, h.cx, i);
    auto field = [&](uint32_t offset) {
        for (unsigned i = 0; i < h.count; ++i)
            if (regs[i].offset == offset) return regs[i].value;
        throw std::runtime_error("missing_gs_register");
    };
    auto groups = [](uint32_t n) { return (n + 31) / 32; };
    const auto output = groups(field(0x1ff) & 1023);
    if (!output) throw std::runtime_error("invalid_gs_output_count");
    const auto work = groups(((field(0x291) >> 11) & 2047) * (field(0x2d3) & 511));
    const auto waves = std::max(1u, std::max(output, work) / (wave32 ? 1u : 2u));
    const auto vs = field(0x1b1);
    const auto positions = 1u + std::popcount((field(0x207) >> 21) & 7u);
    auto vertices = [&](uint32_t n) {
        return waves * (((vs & 128) ? 2048u : n / (1 + ((vs >> 2) & 15))) / output);
    };
    auto exports = [&](uint32_t n) { return waves * ((n / positions * 4) / output); };
    const auto base = std::min(vertices(1024), exports(128));
    const auto cap = std::min({vertices(2048), exports(382), budget >> (wave32 ? 5 : 6), 1024u});
    const float scaled = std::fma(factor, float(std::max(base, cap) - base), float(base));
    if (!(scaled >= 0 && scaled < 0x1p32f)) throw std::runtime_error("invalid_gs_target");
    const auto target = uint32_t(scaled);
    if (target <= base) return result;
    auto fraction = [&](uint32_t low, uint32_t high, uint32_t scale) {
        return uint32_t(std::min<uint64_t>(scale, uint64_t(target - low) * scale / std::max(1u, high - low)));
    };
    if (target < exports(128)) {
        result[1] = 2 * std::max(1u, fraction(vertices(1024), vertices(2048), 1024)) - 1;
        result[3] = 0x7f0000;
    } else {
        result[1] = 0x7ff;
        result[3] = fraction(exports(128), exports(382), 127) << 16;
    }
    return result;
}
}

inline uint64_t gs_query(std::string_view nid, cpu::GuestMemory& mem, const cpu::Registers& r, float factor) {
    const auto publish = [&]<class T>(T result) {
        if (!r.rdi || r.rdi > UINT64_MAX - (sizeof(T) - 1) ||
            mem.write(r.rdi, std::bit_cast<std::array<uint8_t, sizeof(T)>>(result)) != cpu::CopyResult::ok)
            throw std::runtime_error("gs_query_write_denied");
    };
    if (nid == gs_query_nids[0]) {
        const auto h = gs_detail::read<gs_detail::Header>(mem, r.rsi);
        uint32_t bytes = 0;
        for (unsigned i = 0; i < h.count; ++i) {
            const auto item = gs_detail::reg(mem, h.cx, i);
            if (item.offset == 0x1c2 && (item.value & 15) == 2) {
                bytes = 8;
                break;
            }
        }
        publish(bytes);
    } else if (nid == gs_query_nids[1]) {
        publish(gs_detail::allocation(mem, r.rsi, uint32_t(r.rdx), factor));
    } else throw std::runtime_error("unknown_gs_query");
    return 0;
}
}
