#pragma once
#include "scoped_wave.hpp"
#include "scoped_wave_memory.hpp"
#include "scoped_compute.hpp"

namespace ps5::runtime::live_profile {

// The paired program registers were verified by capture_scoped_state.
// Preserve the entry within the complete code allocation, not just the
// short prefix used by the specialized broadcast/store decoders.
struct ScopedWaveProgram {
    uint32_t lo{}, hi{};
    std::optional<uint32_t> resource1;

    void observe(uint32_t reg, uint32_t value) {
        if (reg == 0x20c) lo = value;
        if (reg == 0x20d) hi = value;
        if (reg == 0x212) resource1 = value;
    }

    std::vector<uint32_t> code(const gpu::SubmissionCapture& capture) const {
        const auto entry = (uint64_t(hi & 255) << 40) | (uint64_t(lo) << 8);
        for (const auto& r : capture.resources) {
            if (entry < r.address || entry - r.address >= r.bytes.size()) continue;
            const auto bytes = std::span(r.bytes).subspan(entry - r.address);
            if (bytes.size() % 4 || bytes.size() > 65536)
                throw std::runtime_error("invalid_scoped_wave_code");
            std::vector<uint32_t> words(bytes.size() / 4);
            std::memcpy(words.data(), bytes.data(), bytes.size());
            return words;
        }
        throw std::runtime_error("missing_scoped_wave_program");
    }
};

inline void stage_chain_dispatch(const gpu::SubmissionCapture& capture,
        const ScopedDispatchState& state, const ScopedWaveProgram& program, ScopedWriteSet& writes) {
    if (decode_scoped_image_store(state.code) || decode_scoped_extra(state.code) != ScopedExtraKernel::unknown) {
        stage_scoped_compute(capture, state, writes);
        return;
    }
    ScopedWaveMemory memory(writes);
    try {
        const auto words = std::span(capture.commands.words);
        if (state.offset > words.size() || words.size() - state.offset < 5)
            throw std::runtime_error("invalid_scoped_wave_dispatch");
        const auto p = words.subspan(state.offset, 5);
        // One Wave64 per group. Require XYZ group IDs directly after user
        // data, no scratch, LDS, extra ABI fields or partial local groups.
        const auto count = (state.resource2 >> 1) & 31u;
        const auto components = 1 + ((state.resource2 >> 11) & 3u);
        if (p[0] != 0xc0031500 || p[4] != 0x41 || !program.resource1 ||
            (*program.resource1 & 0x33000u) || components > 3 ||
            state.resource2 != ((count << 1) | 0x380u | ((components-1) << 11)) ||
            count > state.user.size() ||
            !std::all_of(state.present.begin(), state.present.begin()+count, [](bool present) { return present; }))
            throw std::runtime_error("unsupported_scoped_wave_abi");
        size_t groups = 1, lanes = 1;
        for (unsigned i = 0; i < 3; ++i) {
            if (!p[i+1] || p[i+1] > 4096 / groups ||
                !state.threads[i] || state.threads[i] > 64 / lanes)
                throw std::runtime_error("invalid_scoped_wave_grid");
            groups *= p[i+1];
            lanes *= state.threads[i];
        }
        if (lanes != 64) throw std::runtime_error("invalid_scoped_wave_grid");
        const auto code = program.code(capture);
        if (!std::equal(code.begin(), code.begin() + std::min(code.size(), state.code.size()), state.code.begin()))
            throw std::runtime_error("invalid_scoped_wave_code");
        const ScopedWave wave(code);
        if (!wave.size() || wave.size() > (2u << 20) / groups)
            throw std::runtime_error("scoped_wave_budget");
        auto scalar = [&](uint64_t at, std::span<uint32_t> out) { memory.scalar(at, out); };
        auto image = [&](bool store, std::span<const uint32_t,8> descriptor, std::span<const uint32_t> coords,
                         uint32_t mask, std::span<uint32_t> data) {
            memory.image(store, descriptor, coords, mask, data);
        };
        std::array<uint32_t,19> initial{};
        std::copy_n(state.user.begin(), count, initial.begin());
        for (uint32_t z = 0; z < p[3]; ++z)
            for (uint32_t y = 0; y < p[2]; ++y)
                for (uint32_t x = 0; x < p[1]; ++x) {
                    initial[count] = x;
                    initial[count+1] = y;
                    initial[count+2] = z;
                    wave.run(std::span(initial).first(count + 3), state.threads, components, scalar, image);
                }
        memory.stage();
    } catch (...) {
        memory.diagnose(capture.sequence);
        throw;
    }
}
}
