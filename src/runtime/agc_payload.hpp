#pragma once
#include "ps5/cpu.hpp"
#include "runtime/agc_pair.hpp"
#include "services/libc_binding.hpp"

#include <array>
#include <bit>
#include <stdexcept>

namespace ps5::runtime {
inline constexpr auto payload_nid = "V++UgBtQhn0";
inline bool payload_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           services::runtime_function_binding(binding, trap, "libSceAgc.prx", payload_nid);
}

// sceAgcGetDataPacketPayloadAddress, type 1. The address skips the packet
// header and register offset. The caller pins the original reservation size.
// https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libSceAgc/Misc/src/PacketInfo.cpp#L22-L38
template<uint32_t Count = 12>
inline uint64_t agc_payload(cpu::Engine& engine, const cpu::Registers& args, uint32_t reserved_offset) {
    static_assert(std::endian::native == std::endian::little);
    static_assert(Count == 12 || Count == 16 || Count == 20 || Count == 24 || Count == 28 || Count == 30);
    using Packet = std::array<uint32_t, 2 + Count>;
    const auto out = args.rdi, packet = args.rsi;
    if (args.rdx != 1) throw std::runtime_error("unsupported_agc_payload_type");
    std::array<uint8_t, sizeof(Packet)> bytes{};
    auto& memory = engine.memory();
    if (!packet || packet % 4 || packet > UINT64_MAX - bytes.size() ||
        !engine.gpu_readable(packet, bytes.size()) || memory.read(packet, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_agc_payload_packet");
    const auto words = std::bit_cast<Packet>(bytes);
    if (words[0] != (0xc0007600u | (Count << 16)) ||
        (reserved_offset != 12 && (Count != 12 || reserved_offset != 0x8c)) ||
        words[1] != reserved_offset)
        throw std::runtime_error("unsupported_agc_payload_packet");
    const auto address = std::bit_cast<std::array<uint8_t, 8>>(packet + 8);
    if (!out || out % 8 || out > UINT64_MAX - address.size() ||
        (out < packet + bytes.size() && packet < out + address.size()) ||
        memory.write(out, address) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_agc_payload_output");
    return 0;
}

inline uint64_t nested_pixel_payload(cpu::Engine& engine, const cpu::Registers& args, uint32_t offset,
                                     uint64_t sp, const NestedContext& context, const NestedSurface& surface,
                                     uint64_t dcb, auto word) {
    // The guest ran between reservation and lookup. Recheck the
    // selector before publishing the pointer into the guest stack.
    if (sp > UINT64_MAX - 0x40 || !context.matches(sp + 0x40, surface, dcb, word))
        throw std::runtime_error("invalid_pixel_owner");
    return agc_payload<20>(engine, args, offset);
}
}
