#pragma once
#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace ps5::runtime::live_profile {
// AnyPS5 7251c7a8, libSceAgc/{Misc/src/PacketInfo,Patch/src/{Dma,
// WaitRegMem,QueueEndOfPipeAction},Command/src/{Packet,Memory}}.cpp.
// The copied command is GPU-visible. Patching encodes an operand and
// does not dereference it (a DMA source can even be an immediate).
namespace patch_detail {
template<size_t N>
inline auto read(cpu::Engine& engine, uint64_t packet) {
    static_assert(std::endian::native == std::endian::little);
    std::array<uint8_t, N * 4> bytes{};
    if (!packet || packet % 4 || packet > UINT64_MAX - bytes.size() ||
        !engine.gpu_readable(packet, bytes.size()) ||
        engine.memory().read(packet, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_agc_patch_range");
    return std::bit_cast<std::array<uint32_t, N>>(bytes);
}

inline uint64_t store(cpu::Engine& engine, uint64_t address, const auto& value) {
    const auto bytes = std::bit_cast<std::array<uint8_t, sizeof(value)>>(value);
    if (engine.memory().write(address, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("agc_patch_unwritable");
    return 0;
}

inline uint64_t dma(cpu::Engine& engine, const cpu::Registers& args, size_t word) {
    if (read<7>(engine, args.rdi)[0] != 0xc0055000)
        throw std::runtime_error("invalid_agc_dma_packet");
    return store(engine, args.rdi + word * 4, args.rsi);
}
}

inline uint64_t scoped_payload(cpu::Engine& engine, const cpu::Registers& args) {
    const bool registers = uint32_t(args.rdx) != 0;
    const auto out = args.rdi, packet = args.rsi;
    const auto header = patch_detail::read<1>(engine, packet)[0];
    const auto kind = header & 0xc000ffffu;
    const auto count = (header >> 16) & 0x3fff;
    // Cb and DcbState src/Registers.cpp. Compute SH uses the same
    // unflagged opcode. Only SH and UC have empty direct range producers.
    if (registers) {
        if (kind != 0xc0007600u && kind != 0xc0006900u && kind != 0xc0007900u)
            throw std::runtime_error("unsupported_agc_payload_type");
        if (kind == 0xc0006900u && count != 1)
            throw std::runtime_error("invalid_agc_payload_packet");
    } else if (kind != 0xc0001000u) {
        throw std::runtime_error("unsupported_agc_payload_packet");
    }
    const uint64_t bytes = !registers && count == 0x3fff ? 4 : (count + 2) * 4;
    if (packet > UINT64_MAX - bytes || !engine.gpu_readable(packet, bytes))
        throw std::runtime_error("invalid_agc_payload_packet");
    if (!out || out % 8 || out > UINT64_MAX - 8 || (out < packet + bytes && packet < out + 8))
        throw std::runtime_error("invalid_agc_payload_output");
    if (registers) {
        std::vector<uint32_t> words(count + 2);
        if (engine.memory().read(packet, {reinterpret_cast<uint8_t*>(words.data()), bytes}) != cpu::CopyResult::ok ||
            words[1] > 0xffff || count > 0x10000u - words[1])
            throw std::runtime_error("invalid_agc_payload_packet");
        return patch_detail::store(engine, out, packet + 8);
    }
    return patch_detail::store(engine, out, bytes == 4 ? uint64_t{} : packet + 4);
}

inline uint64_t scoped_patch_dma_dst(cpu::Engine& engine, const cpu::Registers& args) {
    return patch_detail::dma(engine, args, 4);
}

inline uint64_t scoped_patch_dma_src(cpu::Engine& engine, const cpu::Registers& args) {
    return patch_detail::dma(engine, args, 2);
}

inline uint64_t scoped_patch_write(cpu::Engine& engine, const cpu::Registers& args) {
    const auto words = patch_detail::read<4>(engine, args.rdi);
    const auto count = (words[0] >> 16) & 0x3fffu;
    // Match append_write_data's DCB encoding. The count includes two address
    // words and at least one payload word. Only the address pair is replaced.
    constexpr uint32_t destination = (1u << 30) | (15u << 8);
    constexpr uint32_t confirm = 1u << 20;
    constexpr uint32_t allowed = destination | (1u << 16) | confirm | (3u << 25);
    if ((words[0] & 0xc000ffffu) != 0xc0003700u || count < 3 ||
        (words[1] & ~allowed) || (!(words[1] & destination) && (words[1] & confirm)) ||
        !engine.gpu_readable(args.rdi, (count + 2) * 4))
        throw std::runtime_error("invalid_agc_write_packet");
    if (args.rsi % 4)
        throw std::runtime_error("invalid_agc_patch_label");
    return patch_detail::store(engine, args.rdi + 8, args.rsi);
}

inline uint64_t scoped_patch_wait(cpu::Engine& engine, const cpu::Registers& args) {
    const auto tag = patch_detail::read<4>(engine, args.rdi)[2] & 0xffff0000u;
    auto patch = [&]<size_t N>(const std::array<uint32_t, N>& p) {
        constexpr bool narrow = N == 14;
        constexpr uint32_t mask = narrow ? 3 : 7;
        const auto flags = p[0] & 4u;
        if (p[0] != (0xc0027900u | flags) || p[1] != 0x342 ||
            tag != (narrow ? 0xc8010000u : 0xc8020000u) ||
            p[4] != (narrow ? 0xc0053c00u : 0xc0079300u) ||
            p[N - 3] != (0xc0017900u | flags) || p[N - 2] != 0x342 || p[N - 1] != 0xc8000000u)
            throw std::runtime_error("invalid_agc_wait_packet");
        if ((args.rsi >> 48) || (args.rsi & mask))
            throw std::runtime_error("invalid_agc_patch_label");
        const auto lo = uint32_t(args.rsi), hi = uint32_t(args.rsi >> 32);
        return patch_detail::store(engine, args.rdi + 8, std::array<uint32_t, 6>{
            tag | hi, lo, p[4], p[5], lo | (p[6] & mask), hi | (p[7] & 0xfffc0000u)});
    };
    if (tag == 0xc8010000u) return patch(patch_detail::read<14>(engine, args.rdi));
    return patch(patch_detail::read<16>(engine, args.rdi));
}

inline uint64_t scoped_patch_release(cpu::Engine& engine, const cpu::Registers& args) {
    const auto header = patch_detail::read<1>(engine, args.rdi)[0];
    uint64_t address = args.rsi;
    uint32_t select;
    size_t word;
    if (header == 0xc0064900u) {
        select = patch_detail::read<8>(engine, args.rdi)[2] >> 29;
        word = 3;
    } else if (header == 0xc0044700u && !(address >> 48)) {
        const auto control = patch_detail::read<6>(engine, args.rdi)[3];
        select = control >> 29;
        address |= uint64_t(control & 0xffff0000u) << 32;
        word = 2;
    } else {
        throw std::runtime_error("invalid_agc_release_packet");
    }
    if (!args.rsi || args.rsi % (select == 2 || select == 3 ? 8 : 4))
        throw std::runtime_error("invalid_agc_patch_label");
    return patch_detail::store(engine, args.rdi + word * 4, address);
}
}
