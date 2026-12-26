#pragma once
#include "runtime/native_startup.hpp"
#include "services/direct_memory.hpp"
#include "services/heap.hpp"
#include "services/vorbis.hpp"

#include <array>
#include <bit>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ps5::runtime {
inline uint64_t first_decoder_entry(const std::array<SampleDecoder, 7>& stages) {
    return first_decoder_entry(stages.front());
}

struct SampleFrame {
    cpu::GuestMemory& memory;
    const cpu::Registers& r;

    uint64_t word(unsigned offset) const {
        std::array<uint8_t, 8> bytes{};
        if (memory.read(r.rbp - offset, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_decoder_frame");
        return std::bit_cast<uint64_t>(bytes);
    }
    uint32_t field(unsigned offset) const { return uint32_t(word(offset)); }

    SampleFrame(cpu::Engine& engine, const SampleDecoder& site, const cpu::Registers& regs, uint64_t fs,
                bool verify) : memory(engine.memory()), r(regs) {
        if (!fs || fs > UINT64_MAX - 0x42000 || r.fs != fs || r.rip != site.entry ||
            r.rsp < fs + 0x2000 || r.rsp >= fs + 0x42000 - 128 ||
            r.rbp != r.rsp + 120 || word(120) != site.caller ||
            (verify && (!site.verified || !site.verified(engine, site.entry, site.caller))))
            throw std::runtime_error("invalid_decoder_frame");
    }

    std::vector<uint8_t> source(const SampleDecoder& site) const {
        const auto input = word(64);
        const auto length = field(68);
        if (!length || length > 4 * 1024 * 1024 || input < site.source_begin ||
            input >= site.source_end || length > site.source_end - input)
            throw std::runtime_error("invalid_decoder_arguments");
        std::vector<uint8_t> bytes(length);
        if (memory.read(input, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_decoder_input");
        return bytes;
    }
};

// Publish only a whole stream into the just-mapped CPU buffer.
inline uint64_t decode_samples(cpu::Engine& engine, const SampleDecoder& site, const cpu::Registers& r,
                               uint64_t fs, uint64_t address, uint64_t size, const services::DirectMemory& direct,
                               std::stop_token cancel, std::chrono::steady_clock::time_point deadline,
                               const std::vector<uint8_t>* original = nullptr) {
    const SampleFrame frame(engine, site, r, fs, true);
    const auto rate = frame.field(36), channels = frame.field(32), frames = frame.field(92);
    if ((channels != 1 && channels != 2) || rate != 48000 || !frames || frames > 8 * 1024 * 1024 ||
        r.rdi != frame.word(88) || r.rsi != channels ||
        r.rdx != address || address != frame.word(104) ||
        r.rcx != uint64_t(frames) * channels || r.rcx * 2 != frame.field(96) ||
        r.rcx * 2 > size || !direct.cpu_contains(address, size))
        throw std::runtime_error("invalid_decoder_arguments");
    const auto source = frame.source(site);
    if (original && *original != source) throw std::runtime_error("changed_decoder_source");
    std::vector<int16_t> pcm(r.rcx);
    services::decode_vorbis(source, pcm, channels, rate, cancel, deadline);
    if (cancel.stop_requested()) throw std::runtime_error("cancelled");
    if (deadline != std::chrono::steady_clock::time_point::max() && std::chrono::steady_clock::now() >= deadline)
        throw std::runtime_error("deadline");
    if (engine.memory().write(address, {reinterpret_cast<const uint8_t*>(pcm.data()), pcm.size() * 2})
        != cpu::CopyResult::ok) throw std::runtime_error("invalid_decoder_output");
    return frames;
}

// One guest handle for the verified worker's consecutive decoder calls.
// Only the checked guest RET advances the next expected stage.
class SampleStream {
    unsigned stage{};
    uint64_t token{}, owner{}, base{}, input{};
    std::vector<uint8_t> source;
    services::VorbisInfo info{};

public:
    bool active() const { return token != 0; }
    unsigned index() const { return stage; }
    void returned() { stage = (stage + 1) % 7; }

    uint64_t invoke(cpu::Engine& engine, const SampleDecoder& site, const cpu::Registers& r,
                    uint64_t fs, services::Heap& heap, uint64_t address, uint64_t size,
                    const services::DirectMemory& direct, std::stop_token cancel,
                    std::chrono::steady_clock::time_point deadline) {
        if (cancel.stop_requested()) throw std::runtime_error("cancelled");
        if (deadline != std::chrono::steady_clock::time_point::max() && std::chrono::steady_clock::now() >= deadline)
            throw std::runtime_error("deadline");
        const SampleFrame frame(engine, site, r, fs, stage == 0);
        if (!stage) {
            if (active() || r.rdi != frame.word(64) || r.rsi != frame.field(68) ||
                r.rdx != r.rbp - 12 || r.rcx)
                throw std::runtime_error("invalid_decoder_arguments");
            auto bytes = frame.source(site);
            auto format = services::inspect_vorbis(bytes, cancel, deadline);
            const auto handle = heap.malloc(16);
            if (!handle) throw std::runtime_error("decoder_heap_exhausted");
            if (engine.memory().write(r.rdx, std::array<uint8_t, 4>{}) != cpu::CopyResult::ok) {
                heap.free(handle);
                throw std::runtime_error("invalid_decoder_output");
            }
            owner = fs;
            base = r.rbp;
            input = r.rdi;
            source = std::move(bytes);
            info = format;
            token = handle;
            return token;
        }
        if (!active() || fs != owner || r.rbp != base || !heap.owns(token, 16) ||
            frame.word(88) != token || (stage == 1 ? r.rsi : r.rdi) != token)
            throw std::runtime_error("invalid_decoder_handle");
        switch (stage) {
        case 1:
            if (r.rdi != base - 36 || engine.memory().write(r.rdi,
                    std::bit_cast<std::array<uint8_t, 24>>(info.words)) != cpu::CopyResult::ok)
                throw std::runtime_error("invalid_decoder_output");
            return r.rdi;
        case 2:
        case 5:
            return 0;
        case 3:
            return info.frames;
        case 4:
            if (frame.word(64) != input || frame.field(68) != source.size() ||
                frame.field(92) != info.frames || r.rsi != info.words[1])
                throw std::runtime_error("invalid_decoder_arguments");
            return decode_samples(engine, site, r, fs, address, size, direct, cancel, deadline, &source);
        case 6:
            heap.free(token);
            token = owner = base = input = 0;
            source.clear();
            info = {};
            return 0;
        default:
            throw std::runtime_error("invalid_decoder_stage");
        }
    }
};
}
