#pragma once

#include "scoped_capture.hpp"
#include "../gpu/save.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

namespace ps5::runtime::live_profile {

// Diagnostic only, on the paused failing chain. Never change the submission,
// expose arbitrary user buffers, or replace the original failure.
inline bool dump_scoped_compute_isa(cpu::Engine& engine, const services::ScopedMap& mappings,
        const services::ScopedShader& shaders, uint64_t descriptor, const gpu::SubmissionCapture& capture,
        auto&& owned, const char* path = std::getenv("PS5_SCOPED_COMPUTE_ISA")) noexcept {
    if (!path || !*path) return false;
    try {
        if (capture.origin != gpu::Origin::live || capture.queue_id != 1 || !capture.sequence ||
            capture.commands.words.size() > gpu::max_submission_words) return false;
        gpu::SubmissionCapture snapshot;
        snapshot.commands = capture.commands;
        ScopedComputeProbe probe;
        std::vector<ScopedDispatchState> states;
        capture_scoped_state(engine, mappings, shaders, descriptor, snapshot, owned, &states, &probe);
        if (states.size() != 1) return false;
        const auto& state = states.front();
        const auto* packet = snapshot.commands.words.data() + state.offset;
        const auto program = shaders.verified_program(engine.memory(), probe.pair, owned);
        if (!program || program->record.type != 0) return false;
        const auto address = (uint64_t(probe.pair[3] & 255) << 40) | (uint64_t(probe.pair[1]) << 8);
        const auto offset = address - program->record.code;
        const auto it = std::ranges::find(snapshot.resources, program->record.code, &gpu::Resource::address);
        if (it == snapshot.resources.end() || it->bytes.size() != program->sizes.code ||
            offset >= it->bytes.size() || !engine.gpu_readable(program->record.code, program->sizes.code)) return false;
        const auto size = std::min<size_t>(it->bytes.size() - offset, 64u * 1024);
        std::string text;
        auto word = [&](uint32_t value) {
            char buf[10];
            std::snprintf(buf, sizeof(buf), " %08x", value);
            text += buf;
        };
        text = "SCOPED_COMPUTE_V1\nsequence";
        word(capture.sequence);
        text += "\ndispatch";
        for (unsigned i = 1; i < 5; ++i) word(packet[i]);
        text += "\nthreads";
        for (auto t : state.threads) word(t);
        text += "\nprogram";
        word(probe.pair[1]); word(probe.pair[3]);
        text += "\nresources";
        word(probe.resource1); word(state.resource2);
        text += "\nuser";
        for (size_t i = 0; i < state.present.size(); ++i) {
            if (state.present[i]) word(state.user[i]);
            else text += " --------";
        }
        text += "\nbytes";
        word(uint32_t(it->bytes.size() - offset)); word(uint32_t(size));
        text += "\nisa";
        for (size_t i = 0; i < size; i += 4) {
            uint32_t opcode;
            std::memcpy(&opcode, it->bytes.data() + offset + i, 4);
            word(opcode);
        }
        text += '\n';
        gpu::save_capture(path, {reinterpret_cast<const uint8_t*>(text.data()), text.size()});
        return true;
    } catch (...) {
        return false;
    }
}
}
