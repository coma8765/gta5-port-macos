#pragma once
#include "runtime/agc_scratch.hpp"

namespace ps5::runtime {
// claimore22/ps5rs 6122a08e05bebf74f997358fa6ed3138e11fedeb,
// data/stubs/by_library/libSceAgc.txt:12,22,146.
enum class PatchOp { payload, write, wait, release };
inline constexpr auto patch_write_nid = "fPSCdQxgpSw";
inline constexpr auto patch_wait_nid = "3KDcnM3lrcU";
inline constexpr auto patch_release_nid = "0fWWK5uG9rQ";

inline bool patch_write_binding(const loader::Binding& b, uint64_t trap) {
    return scratch_binding(b, trap, patch_write_nid);
}
inline bool patch_wait_binding(const loader::Binding& b, uint64_t trap) {
    return scratch_binding(b, trap, patch_wait_nid);
}
inline bool patch_release_binding(const loader::Binding& b, uint64_t trap) {
    return scratch_binding(b, trap, patch_release_nid);
}

// AnyPS5 7251c7a862859da6026950850db2287ae027ba14, core/libs/prx/libSceAgc/
// Misc/src/PacketInfo.cpp:22-39, Patch/src/WaitRegMem.cpp:25-30,54-72,93-96,
// Patch/src/QueueEndOfPipeAction.cpp:38-48. Only relocate the verified template.
inline uint64_t agc_patch(cpu::Engine& engine, const cpu::Registers& args, PatchOp op,
                          uint64_t packet_base, bool surface = false) {
    auto& memory = engine.memory();
    using Bytes = std::array<uint8_t, sizeof(scratch_words)>;
    Bytes bytes{};
    if (!packet_base || packet_base % 4 || packet_base > UINT64_MAX - bytes.size() ||
        !engine.gpu_readable(packet_base, bytes.size()) ||
        memory.read(packet_base, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_agc_patch_range");

    // The guest aligns the type-0 NOP payload pointer to eight bytes. The
    // same label appears in both the WAIT wrapper and its inner command.
    const uint64_t payload = packet_base + 4, label = (payload + 7) & ~uint64_t{7};
    const uint32_t lo = uint32_t(label), hi = uint32_t(label >> 32);
    auto expected = scratch_template(surface);
    auto verify = [&] {
        if (bytes != std::bit_cast<Bytes>(expected))
            throw std::runtime_error("changed_agc_patch_template");
    };
    if (op == PatchOp::payload) {
        verify();
        const auto out = args.rdi;
        if (args.rsi != packet_base || args.rdx || !out || out % 8 || out > UINT64_MAX - 8 ||
            (out < packet_base + bytes.size() && packet_base < out + 8) ||
            memory.write(out, std::bit_cast<std::array<uint8_t, 8>>(payload)) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_agc_patch_payload");
        return 0;
    }
    if (args.rsi != label || hi > 0xffff) throw std::runtime_error("invalid_agc_patch_label");
    auto patch = [&](size_t command, size_t first, size_t count) -> uint64_t {
        if (args.rdi != packet_base + command * 4)
            throw std::runtime_error("invalid_agc_patch_command");
        const auto updated = std::bit_cast<Bytes>(expected);
        if (memory.write(packet_base + first * 4, std::span(updated).subspan(first * 4, count * 4))
            != cpu::CopyResult::ok) throw std::runtime_error("agc_patch_unwritable");
        return 0;
    };

    if (op == PatchOp::write) verify();
    expected[12] = lo;
    expected[13] = hi;
    if (op == PatchOp::write) return patch(10, 12, 2);

    if (op == PatchOp::wait) verify();
    expected[25] |= hi;
    expected[26] = lo;
    expected[29] = lo;
    expected[30] = hi;
    if (op == PatchOp::wait) return patch(23, 25, 6);

    if (op != PatchOp::release) throw std::runtime_error("invalid_agc_patch_op");
    verify();
    expected[18] = lo;
    expected[19] = hi;
    return patch(15, 18, 2);
}
}
