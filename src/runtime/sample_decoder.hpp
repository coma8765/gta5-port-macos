#pragma once
#include "runtime/native_startup.hpp"
#include "services/direct_memory.hpp"
#include "services/vorbis.hpp"

#include <array>
#include <bit>
#include <stdexcept>
#include <vector>

namespace ps5::runtime {
// The caller keeps the encoded span and the requested PCM format in
// its frame. Only a whole stream into the just-mapped CPU buffer qualifies.
inline uint64_t decode_samples(cpu::Engine& engine, const SampleDecoder& site, const cpu::Registers& r,
                               uint64_t fs, uint64_t address, uint64_t size, const services::DirectMemory& direct,
                               std::stop_token cancel, std::chrono::steady_clock::time_point deadline) {
    auto word = [&](uint64_t address) {
        std::array<uint8_t, 8> bytes{};
        if (engine.memory().read(address, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_decoder_frame");
        return std::bit_cast<uint64_t>(bytes);
    };
    if (!fs || fs > UINT64_MAX - 0x42000 || r.fs != fs || r.rip != site.entry ||
        r.rsp < fs + 0x2000 || r.rsp >= fs + 0x42000 - 128 ||
        r.rbp != r.rsp + 120 || word(r.rsp) != site.caller ||
        !site.verified || !site.verified(engine, site.entry, site.caller))
        throw std::runtime_error("invalid_decoder_frame");
    auto field = [&](unsigned offset) { return uint32_t(word(r.rbp - offset)); };
    const auto input = word(r.rbp - 64);
    const auto length = field(68), rate = field(36), channels = field(32), frames = field(92);
    if ((channels != 1 && channels != 2) || rate != 48000 || !frames || frames > 8 * 1024 * 1024 ||
        !length || length > 4 * 1024 * 1024 || input < site.source_begin ||
        input >= site.source_end || length > site.source_end - input ||
        r.rdi != word(r.rbp - 88) || r.rsi != channels ||
        r.rdx != address || address != word(r.rbp - 104) ||
        r.rcx != uint64_t(frames) * channels || r.rcx * 2 != field(96) ||
        r.rcx * 2 > size || !direct.cpu_contains(address, size))
        throw std::runtime_error("invalid_decoder_arguments");
    std::vector<uint8_t> source(length);
    if (engine.memory().read(input, source) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_decoder_input");
    std::vector<int16_t> pcm(r.rcx);
    services::decode_vorbis(source, pcm, channels, rate, cancel, deadline);
    if (cancel.stop_requested()) throw std::runtime_error("cancelled");
    if (std::chrono::steady_clock::now() >= deadline) throw std::runtime_error("deadline");
    if (engine.memory().write(address, {reinterpret_cast<const uint8_t*>(pcm.data()), pcm.size() * 2})
        != cpu::CopyResult::ok) throw std::runtime_error("invalid_decoder_output");
    return frames;
}
}
