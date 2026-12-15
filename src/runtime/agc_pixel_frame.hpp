#pragma once
#include "ps5/cpu.hpp"
#include "runtime/agc_topology.hpp"

#include <array>
#include <bit>

namespace ps5::runtime {
// The primitive writer runs inside the next target preparation. Its
// reservation and lookup share five outer frames with the same returns.
inline bool valid_primitive_frame(cpu::Engine& engine, uint64_t sp, uint64_t bias, bool following = false) {
    if (!sp || sp > UINT64_MAX - 0x1f8 || !bias || bias > UINT64_MAX - 0x263b32) return false;
    auto matches = [&](uint64_t offset, uint64_t parent, uint64_t resume) {
        std::array<uint8_t, 16> data{};
        return engine.memory().read(sp + offset, data) == cpu::CopyResult::ok &&
               std::bit_cast<std::array<uint64_t, 2>>(data) ==
                   std::array<uint64_t, 2>{sp + parent, bias + resume};
    };
    return matches(0x68, 0x98, 0x24edd) && matches(0x98, 0xd8, 0x1a242) &&
           matches(0xd8, 0x108, 0x261d56) && matches(0x108, 0x178, following ? 0x2623d6 : 0x26236f) &&
           matches(0x178, 0x1f8, 0x263b32);
}

// The source and destination are both produced by checked SH writers.
// Recheck their live headers and the published payload slot after lookup.
inline bool valid_primitive_copy(cpu::Engine& engine, const cpu::Registers& r, uint64_t bias,
                                 uint64_t owner, uint64_t dcb, uint64_t first, uint64_t packet,
                                 bool following = false, bool direct = false,
                                 const NestedSurface* nested = nullptr) {
    constexpr uint64_t header = (uint64_t{0x8c} << 32) | 0xc00c7600;
    auto matches = [&](uint64_t address, uint64_t value) {
        std::array<uint8_t, 8> bytes{};
        return engine.memory().read(address, bytes) == cpu::CopyResult::ok &&
               std::bit_cast<uint64_t>(bytes) == value;
    };
    if (!dcb || dcb > UINT64_MAX - 23 || !owner || !first || first >= packet ||
        packet - first < 56 || packet > UINT64_MAX - 56 || ((first | packet) & 3) ||
        r.rsp < 32) return false;
    if (nested) {
        if (!direct || owner != nested->storage ||
            !valid_nested_writer(engine, r.rsp - 32, dcb, bias, *nested)) return false;
    } else if (direct) {
        if (!valid_direct_writer(engine, r.rsp - 32, dcb, bias, owner)) return false;
    } else if (!valid_primitive_frame(engine, r.rsp - 32, bias, following) ||
               !matches(r.rsp + 0x90, following ? bias + 0x1c839 : dcb) ||
               !matches(r.rsp + 0x98, dcb) || !matches(r.rsp + 0x138, owner) ||
               !matches(r.rsp + 0x140, owner)) return false;
    return r.rbp == r.rsp + 0x48 && r.rdi == packet + 8 && r.rsi == first + 8 && r.rdx == 48 &&
           matches(r.rsp + 8, packet) && matches(r.rsp + 16, r.rdi) &&
           matches(dcb + 16, packet + 56) && engine.gpu_readable(first, 56) &&
           engine.gpu_readable(packet, 56) && matches(first, header) && matches(packet, header);
}

// Both the SH reservation and its payload lookup retain these three frames.
// Only pair each direct resource writer with its own enclosing call site.
inline bool valid_pixel_frame(cpu::Engine& engine, uint64_t sp, uint64_t bias, uint64_t expected_outer = 0) {
    static_assert(std::endian::native == std::endian::little);
    if (!sp || sp > UINT64_MAX - 0x128 || bias > UINT64_MAX - 0x261637) return false;
    auto matches = [&](uint64_t offset, uint64_t parent, uint64_t resume) {
        std::array<uint8_t, 16> data{};
        return engine.memory().read(sp + offset, data) == cpu::CopyResult::ok &&
               std::bit_cast<std::array<uint64_t, 2>>(data) == std::array<uint64_t, 2>{parent, resume};
    };
    if (!matches(0xf8, sp + 0x128, bias + 0x261637)) return false;
    auto writer = [&](uint64_t inner, uint64_t outer) {
        return (!expected_outer || expected_outer == bias + outer) &&
               matches(0x68, sp + 0xa8, bias + inner) &&
               matches(0xa8, sp + 0xf8, bias + outer);
    };
    return writer(0x25ae3, 0x1d434) || writer(0x256e3, 0x1d46d) || writer(0x255e3, 0x1d4a3);
}

// These two state selections share the reservation trap but use different
// resource writers. A valid frame from the other writer cannot authorize it.
inline bool valid_pixel_writer(cpu::Engine& engine, uint64_t sp, uint64_t bias, uint32_t words) {
    if ((words != 16 && words != 28) || bias > UINT64_MAX - 0x261637) return false;
    return valid_pixel_frame(engine, sp, bias, bias + (words == 28 ? 0x1d46d : 0x1d434));
}
}
