#pragma once

#include "scoped_compute.hpp"
#include "scoped_image_copy.hpp"

namespace ps5::runtime::live_profile {
// The structural plan owns dispatch boundaries. Fold registers once so
// each operation uses the LO/HI pair active at its own command offset.
struct ScopedIndexedWork {
    struct Launch {
        ScopedDispatchState state;
        std::optional<ScopedCopyShader> copy;
    };
    std::vector<Launch> launches;
    std::vector<gpu::Snapshot> memory;
    size_t next{}, budget = 8u << 20;

    void stage(cpu::Engine& engine, const services::ScopedMap& mappings,
               const gpu::SubmissionCapture& capture, ScopedWriteSet& journal, size_t offset) {
        if (next >= launches.size() || launches[next].state.offset != offset)
            throw std::runtime_error("incomplete_indexed_work");
        const auto& launch = launches[next];
        if (launch.copy) stage_image_copy(engine, mappings, journal, *launch.copy, memory, budget);
        else stage_scoped_compute(capture, launch.state, journal);
        ++next;
    }
};

inline ScopedIndexedWork capture_indexed_work(const gpu::SubmissionCapture& capture,
        std::span<const size_t> offsets, auto&& verify) {
    std::vector<services::Shader::ProgramPair> programs;
    auto states = capture_indexed_compute(capture, offsets, [&](auto pair) {
        programs.push_back(pair);
        return std::array<uint32_t,scoped_extra_words>{};
    });
    ScopedIndexedWork work;
    size_t copies = 0;
    for (size_t i = 0; i < states.size(); ++i) {
        auto& state = states[i];
        const auto& pair = programs[i];
        if (state.resource2 == copy_resource2) {
            if (++copies > 32) throw std::runtime_error("scoped_copy_work_limit");
            if (copies == 1)
                for (const auto& r : capture.resources) work.memory.push_back({r.address,r.bytes});
            work.launches.push_back({state,bind_scoped_copy(capture, state, pair, verify)});
            continue;
        }
        const auto program = verify(pair);
        if (!program || pair[0] != 0x20c)
            throw std::runtime_error("unverified_indexed_compute");
        const auto entry = (uint64_t(pair[3] & 255) << 40) | (uint64_t(pair[1]) << 8);
        const auto offset = entry - program->record.code;
        const auto bytes = scoped_input(capture, program->record.code, program->sizes.code);
        if (offset > bytes.size() || bytes.size() - offset < 15 * sizeof(uint32_t))
            throw std::runtime_error("invalid_indexed_compute_entry");
        std::array<uint32_t, scoped_extra_words> prefix{};
        std::memcpy(prefix.data(), bytes.data() + offset, std::min<size_t>(bytes.size() - offset, sizeof(prefix)));
        const auto kind = decode_scoped_extra(prefix);
        if (kind != ScopedExtraKernel::buffer_x && kind != ScopedExtraKernel::buffer_xyzw &&
            !decode_scoped_image_store(prefix))
            throw std::runtime_error("unsupported_indexed_compute");
        state.code = prefix;
        work.launches.push_back({state,{}});
    }
    return work;
}
}
