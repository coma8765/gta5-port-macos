#pragma once
#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <span>
#include <vector>

namespace ps5::runtime {
// https://github.com/StonedModder/ps5-3.20_libs/blob/main/libSceAgc.c#L1497
inline constexpr auto reset_queue_nid = "TRO721eVt4g";
inline bool reset_queue_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           services::runtime_function_binding(binding, trap, "libSceAgc.prx", reset_queue_nid);
}

// AnyPS5 7251c7a862859da6026950850db2287ae027ba14, core/libs/SceTypes.hpp:400-409,
// prx/libSceAgc/Command/src/Packet.cpp:101-113,195-217,238-246.
// Only the in-place allocation path. No invocation of guest growth callbacks.
namespace agc_queue_detail {
// Packet.cpp writes guest memory. A guest allocator can return CPU staging
// storage, which is never sufficient evidence for a GPU submission.
enum class Destination { gpu, guest_recording };
inline uint64_t append(cpu::Engine& engine, uint64_t buffer, std::span<const uint32_t> words,
                       std::span<uint8_t> prior, std::span<uint8_t> packet,
                       Destination destination = Destination::gpu) {
    static_assert(std::endian::native == std::endian::little);
    struct Buffer {
        uint64_t bottom, top, up, down, callback, user_data;
        uint32_t reserved_dw, padding;
    };
    static_assert(sizeof(Buffer) == 56 && offsetof(Buffer, up) == 16 && offsetof(Buffer, reserved_dw) == 48);
    auto& memory = engine.memory();
    std::array<uint8_t, sizeof(Buffer)> bytes{};
    if (!buffer || buffer % alignof(Buffer) || buffer > UINT64_MAX - bytes.size() ||
        memory.read(buffer, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_agc_command_buffer");
    const auto b = std::bit_cast<Buffer>(bytes);
    const auto down = b.down ? b.down : b.top;
    if (!b.bottom || ((b.bottom | b.top | b.up | down) & 3) ||
        b.bottom > b.up || b.up > down || down > b.top)
        throw std::runtime_error("invalid_agc_command_cursors");
    const auto count = (down - b.up) / 4;
    if (count < uint64_t{b.reserved_dw} + prior.size() / 4 || count - b.reserved_dw > UINT32_MAX)
        throw std::runtime_error("unsupported_agc_command_capacity");

    const uint64_t next = b.up + prior.size(); // Bounded by down.
    if ((b.up < buffer + bytes.size() && buffer < next) ||
        (destination == Destination::gpu && !engine.gpu_readable(b.up, prior.size())) ||
        memory.read(b.up, prior) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_agc_packet_range");
    // A reserved payload keeps its original bytes. One checked write validates
    // the whole extent before publishing the cursor while the guest is paused.
    if (words.size_bytes() < packet.size())
        std::memcpy(packet.data() + words.size_bytes(), prior.data() + words.size_bytes(),
                    packet.size() - words.size_bytes());
    std::memcpy(packet.data(), words.data(), words.size_bytes());
    if (memory.write(b.up, packet) != cpu::CopyResult::ok)
        throw std::runtime_error("agc_packet_unwritable");
    try {
        if (memory.write(buffer + offsetof(Buffer, up), std::bit_cast<std::array<uint8_t, 8>>(next)) != cpu::CopyResult::ok)
            throw std::runtime_error("agc_cursor_unwritable");
    } catch (...) {
        if (memory.write(b.up, prior) != cpu::CopyResult::ok)
            throw std::runtime_error("agc_packet_rollback_failed");
        throw;
    }
    return b.up;
}
}

template<size_t N, size_t Preserved = 0>
uint64_t append_agc_packet(cpu::Engine& engine, uint64_t buffer, const std::array<uint32_t, N>& words) {
    static_assert(N && N <= 0x4001 && Preserved <= 0x4001 - N);
    std::array<uint8_t, (N + Preserved) * sizeof(uint32_t)> prior{}, packet{};
    return agc_queue_detail::append(engine, buffer, words, prior, packet);
}

inline uint64_t append_agc_packet(cpu::Engine& engine, uint64_t buffer,
                                 std::span<const uint32_t> words, size_t preserved) {
    if (words.empty() || words.size() > 0x4001 || preserved > 0x4001 - words.size())
        throw std::runtime_error("unsupported_agc_packet_size");
    const auto size = (words.size() + preserved) * sizeof(uint32_t);
    // Short variable-length packets, including a WriteData header and
    // up to 64 payload words, need no heap allocation. append fills both
    // spans completely before use, including any reserved tail bytes.
    constexpr size_t local_bytes = 68 * sizeof(uint32_t);
    if (size <= local_bytes) {
        std::array<uint8_t, local_bytes> prior, packet;
        return agc_queue_detail::append(engine, buffer, words,
            std::span(prior).first(size), std::span(packet).first(size));
    }
    std::vector<uint8_t> prior(size), packet(size);
    return agc_queue_detail::append(engine, buffer, words, prior, packet);
}

// AnyPS5, prx/libSceAgc/DcbFlow/src/Control.cpp:39-43. The operation is
// validated but only the state is encoded. This records a packet without submitting it.
inline uint64_t agc_reset_queue(cpu::Engine& engine, const cpu::Registers& args) {
    if (args.rsi > 0xfff || args.rdx > 0xf)
        throw std::runtime_error("unsupported_agc_reset_queue");
    return append_agc_packet(engine, args.rdi, std::array{0xc0001200u, uint32_t(args.rdx)});
}
}
