#pragma once
#include "runtime/agc_queue.hpp"
#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <span>
#include <stdexcept>

namespace ps5::runtime {
// StonedModder/ps5-3.20_libs, libSceAgc.c:1433,1436,1538,1540.
enum class ScratchOp { nop, write, release, wait };
inline constexpr auto scratch_nop_nid = "LtTouSCZjHM";
inline constexpr auto scratch_write_nid = "i1jyy49AjXU";
inline constexpr auto scratch_release_nid = "wr23dPKyWc0";
inline constexpr auto scratch_wait_nid = "VmW0Tdpy420";

inline bool scratch_binding(const loader::Binding& b, uint64_t trap, const char* nid) {
    return trap && trap != UINT64_MAX && services::runtime_function_binding(b, trap, "libSceAgc.prx", nid);
}
inline bool scratch_nop_binding(const loader::Binding& b, uint64_t trap) {
    return scratch_binding(b, trap, scratch_nop_nid);
}
inline bool scratch_write_binding(const loader::Binding& b, uint64_t trap) {
    return scratch_binding(b, trap, scratch_write_nid);
}
inline bool scratch_release_binding(const loader::Binding& b, uint64_t trap) {
    return scratch_binding(b, trap, scratch_release_nid);
}
inline bool scratch_wait_binding(const loader::Binding& b, uint64_t trap) {
    return scratch_binding(b, trap, scratch_wait_nid);
}

// Generic standalone sceAgcCbReleaseMem encoding, matching AnyPS5
// 7251c7a862859da6026950850db2287ae027ba14, Cb/src/Sync.cpp:13-50.
// The active scratch path below remains the verified guest template and patch sequence.
inline std::array<uint32_t, 8> agc_release_words(cpu::Engine& engine, const cpu::Registers& args) {
    if (!args.rsp || args.rsp > UINT64_MAX - 52)
        throw std::runtime_error("invalid_agc_release_stack");
    auto read = [&](auto address, auto value) {
        using T = decltype(value);
        std::array<uint8_t, sizeof(T)> bytes{};
        if (engine.memory().read(address, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_agc_release_stack");
        return std::bit_cast<T>(bytes);
    };
    const auto data_select = static_cast<uint8_t>(read(args.rsp + 8, uint8_t{})) & 7u;
    const auto data = read(args.rsp + 16, uint64_t{});
    const auto gds_offset = read(args.rsp + 24, uint16_t{});
    const auto gds_size = read(args.rsp + 32, uint16_t{});
    const auto interrupt = static_cast<uint8_t>(read(args.rsp + 40, uint8_t{})) & 7u;
    const auto interrupt_context = read(args.rsp + 48, uint32_t{}) & 0x7ffffffu;
    const auto action_abi = static_cast<uint8_t>(args.rsi);
    const auto event_index = static_cast<uint32_t>(action_abi >= 0x2f ? 6 : 5);
    const auto action = action_abi & 0x3fu;
    auto address = args.r9;
    auto value = data;
    if (interrupt == 4) {
        address = 0;
        value = 0;
    } else if (data_select == 5) {
        value = gds_offset | (static_cast<uint64_t>(gds_size) << 16);
    }
    if (address) {
        const auto alignment = data_select == 2 || data_select == 3 ? 8u : 4u;
        address &= ~uint64_t(alignment - 1);
    }
    auto control = static_cast<uint32_t>(args.rdx) & 0xfffu;
    if ((control & 0x300u) == 0x100u) control |= 0x200u;
    return {
        0xc0064900u,
        action | (event_index << 8) | (control << 12) |
            ((static_cast<uint32_t>(args.r8) & 3u) << 25),
        ((static_cast<uint32_t>(args.rcx) & 3u) << 16) | (static_cast<uint32_t>(interrupt) << 24) |
            (static_cast<uint32_t>(data_select) << 29),
        static_cast<uint32_t>(address), static_cast<uint32_t>(address >> 32),
        static_cast<uint32_t>(value), static_cast<uint32_t>(value >> 32), interrupt_context};
}

inline uint64_t agc_release_standalone(cpu::Engine& engine, const cpu::Registers& args) {
    return append_agc_packet(engine, args.rdi, agc_release_words(engine, args));
}

// This helper builds a template on the guest stack. It never submits it,
// invokes a growth callback or performs the encoded memory operations.
// AnyPS5 7251c7a862859da6026950850db2287ae027ba14, core/libs/prx/libSceAgc/
// Cb/src/Sync.cpp:13-50, Command/src/Packet.cpp:253-258, Command/src/Memory.cpp:65-126.
inline constexpr std::array<uint32_t, 37> scratch_words{
    0xc0081000, 0, 0, 0, 0, 0, 0, 0, 0, 0, // NOP
    0xc0033700, 0x100200, 0, 0, 0,           // WRITE_DATA
    0xc0064900, 0x514, 0x20010000, 0, 0, 1, 0, 0, // RELEASE_MEM
    0xc0027904, 0x342, 0xc8010000, 0,         // WAIT_REG_MEM with DCB tags
    0xc0053c00, 0x13, 0, 0, 1, UINT32_MAX, 0x19, 0xc0017904, 0x342, 0xc8000000
};

// Both observed RELEASE_MEM actions use event index 5.
inline constexpr auto scratch_template(bool surface) {
    auto words = scratch_words;
    if (surface) words[16] = 0x52d;
    return words;
}

inline uint64_t agc_scratch(cpu::Engine& engine, const cpu::Registers& r, ScratchOp op,
                            uint64_t descriptor, uint64_t callback, bool surface = false) {
    static_assert(std::endian::native == std::endian::little);
    if (descriptor < 0x90 || descriptor > UINT64_MAX - 0x468 || descriptor % 8 ||
        r.rdi != descriptor || !callback || callback > UINT64_MAX - 0x1007d)
        throw std::runtime_error("invalid_agc_scratch_frame");
    auto& memory = engine.memory();
    auto read = [&]<typename T>(uint64_t address, T) {
        std::array<uint8_t, sizeof(T)> bytes{};
        if (memory.read(address, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("unreadable_agc_scratch");
        return std::bit_cast<T>(bytes);
    };
    const auto frame = descriptor + 0x468;
    const auto bottom = descriptor + 56;
    const auto top = bottom + 0x400;
    const auto b = read(descriptor, std::array<uint64_t, 7>{});
    if (b[0] != bottom || b[1] != top || b[3] != top || b[4] != callback || b[5] || uint32_t(b[6]) ||
        engine.gpu_readable(descriptor, 1) || engine.gpu_readable(top - 1, 1))
        throw std::runtime_error("invalid_agc_scratch_descriptor");

    auto emit = [&](size_t first, size_t end) {
        const auto up = bottom + first * 4;
        if (b[2] != up || end <= first || end > scratch_words.size() || end * 4 > top - bottom)
            throw std::runtime_error("invalid_agc_scratch_cursor");
        using Bytes = std::array<uint8_t, sizeof(scratch_words)>;
        const auto expected = std::bit_cast<Bytes>(scratch_template(surface));
        const auto prior = read(bottom, Bytes{});
        if (!std::equal(expected.begin(), expected.begin() + first * 4, prior.begin()))
            throw std::runtime_error("invalid_agc_scratch_prefix");
        const auto size = (end - first) * 4;
        if (memory.write(up, std::span(expected).subspan(first * 4, size)) != cpu::CopyResult::ok)
            throw std::runtime_error("agc_packet_unwritable");
        try {
            const uint64_t next = up + size;
            if (memory.write(descriptor + 16, std::bit_cast<std::array<uint8_t, 8>>(next)) != cpu::CopyResult::ok)
                throw std::runtime_error("agc_cursor_unwritable");
        } catch (...) {
            if (memory.write(up, std::span(prior).subspan(first * 4, size)) != cpu::CopyResult::ok)
                throw std::runtime_error("agc_packet_rollback_failed");
            throw;
        }
        return up;
    };

    const auto sp = r.rsp;
    switch (op) {
    case ScratchOp::nop:
        if (sp != frame - 0x488 || r.rbp != frame || r.rsi != 10) break;
        return emit(0, 10);
    case ScratchOp::write:
        if (sp != frame - 0x498 || r.rbp != frame || r.rsi != 4 || r.rdx || r.rcx ||
            r.r8 != descriptor - 4 || r.r9 != 1 || read(r.r8, uint32_t{}) ||
            read(sp + 8, uint8_t{}) || read(sp + 16, uint8_t{}) != 1) break;
        return emit(10, 15);
    case ScratchOp::release:
        if (sp != frame - 0x4f8 || r.rbp != sp + 0x48 || read(r.rbp, uint64_t{}) != frame ||
            read(r.rbp + 8, uint64_t{}) != callback + 0x1007d || r.rsi != (surface ? 0x2du : 0x14u) || r.rdx ||
            r.rcx != 1 || r.r8 || r.r9 || read(sp + 8, uint8_t{}) != 1 ||
            read(sp + 16, uint64_t{}) != 1 || read(sp + 24, uint16_t{}) ||
            read(sp + 32, uint16_t{}) != 1 || read(sp + 40, uint8_t{}) || read(sp + 48, uint32_t{})) break;
        return emit(15, 23);
    case ScratchOp::wait:
        if (sp != frame - 0x4a8 || r.rbp != frame || r.rsi || r.rdx != 3 || r.rcx || r.r8 || r.r9 ||
            read(sp + 8, uint64_t{}) != 1 || read(sp + 16, uint64_t{}) != UINT32_MAX ||
            read(sp + 24, uint32_t{}) != 0x190) break;
        return emit(23, 37);
    }
    throw std::runtime_error("unsupported_agc_scratch_arguments");
}
}
