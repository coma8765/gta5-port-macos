#pragma once
#include "runtime/agc_queue.hpp"

namespace ps5::runtime {
// AnyPS5 7251c7a862859da6026950850db2287ae027ba14,
// libSceAgc/Cb/src/Registers.cpp and Command/src/Packet.cpp.
inline uint64_t agc_sh_register_range(cpu::Engine& engine, const cpu::Registers& args) {
    const auto offset = uint32_t(args.rsi);
    const auto count = uint32_t(args.rcx);
    if (!count)
        return append_agc_packet(engine, args.rdi, std::array{0xc0007600u, offset & 0xffffu});
    if (count > 0x3fff || offset > 0xffff || count > 0x10000u - offset)
        throw std::runtime_error("invalid_agc_register_range");
    const std::array header{0xc0007600u | (count << 16), offset};
    if (!args.rdx)
        return append_agc_packet(engine, args.rdi, header, count);
    std::vector<uint32_t> words(2 + count);
    std::memcpy(words.data(), header.data(), sizeof(header));
    // The source can overlap the packet the DCB is about to allocate.
    const size_t bytes = count * sizeof(uint32_t);
    if (args.rdx > UINT64_MAX - bytes ||
        engine.memory().read(args.rdx, {reinterpret_cast<uint8_t*>(words.data() + 2), bytes})
            != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_agc_register_range_source");
    return append_agc_packet(engine, args.rdi, words, 0);
}

// AnyPS5 at the same revision, libSceAgc/Misc/src/PacketInfo.cpp.
// Use GetPacketSize's extent for the guest-memory and overlap checks.
inline uint64_t agc_packet_payload_address(cpu::Engine& engine, const cpu::Registers& args) {
    const auto out = args.rdi, cmd = args.rsi;
    const auto type = uint32_t(args.rdx);
    auto& memory = engine.memory();
    std::array<uint8_t, 4> bytes{};
    if (!cmd || cmd % 4 || cmd > UINT64_MAX - 8 ||
        memory.read(cmd, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_agc_payload_packet");
    const auto header = std::bit_cast<uint32_t>(bytes);
    if ((header & 0xc0000000u) != 0xc0000000u)
        throw std::runtime_error("invalid_agc_payload_packet");
    const auto count = (header >> 16) & 0x3fffu;
    const uint64_t size = (header & 0x3fffff00u) == 0x3fff1000u ? 4 : 4 * (count + 2);
    if (cmd > UINT64_MAX - size || !engine.gpu_readable(cmd, size))
        throw std::runtime_error("invalid_agc_payload_packet");
    const uint64_t payload = type ? cmd + 8 : count == 0x3fff ? 0 : cmd + 4;
    if (!out || out % 8 || out > UINT64_MAX - 8 ||
        (out < cmd + size && cmd < out + 8) ||
        memory.write(out, std::bit_cast<std::array<uint8_t, 8>>(payload)) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_agc_payload_output");
    return 0;
}
}
