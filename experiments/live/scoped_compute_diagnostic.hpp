#pragma once

#include "scoped_capture.hpp"
#include "../gpu/save.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

namespace ps5::runtime::live_profile {

// Report a bounded set of control words even if an indirect table or
// program cannot be verified. Inspect only the captured command suffix.
// Do not chase subsequent tables, descriptors, jumps or guest addresses.
inline void report_compute_probe(FILE* out, cpu::Engine& engine, const services::ScopedMap& mappings,
        const services::ScopedShader& shaders, const gpu::SubmissionCapture& capture,
        ScopedComputeProbe probe, const char* reason) noexcept {
    if (!out) return;
    try {
        const auto& words = capture.commands.words;
        std::array<uint32_t,4> dispatch{};
        if (words.size() <= gpu::max_submission_words) {
            for (size_t at = probe.offset; at < words.size();) {
                const auto h = words[at];
                const auto n = 2u + ((h >> 16) & 0x3fff);
                if ((h >> 30) != 3 || n > words.size() - at) break;
                if (h == 0xc0031500) {
                    std::copy_n(words.data() + at + 1, 4, dispatch.begin());
                    break;
                }
                if ((h & 0xffff) == 0x7600 && n >= 3) {
                    const auto reg = words[at + 1];
                    if (reg >= 0x400 || n - 2 > 0x400 - reg) break;
                    for (size_t i = 2; i < n; ++i) probe.observe(reg + i - 2, words[at + i]);
                } else if (h != 0xc0036300 || at != probe.offset) break;
                at += n;
            }
        }
        std::array<char,1536> line{};
        size_t used{};
        auto append = [&](const char* format, auto... values) {
            const auto left = line.size() - used;
            const int n = std::snprintf(line.data() + used, left, format, values...);
            if (n > 0) used += std::min<size_t>(n, left - 1);
        };
        append("COMPUTE_PROBE sequence=%u offset=%zu reason=%.64s", capture.sequence,
               probe.offset, probe.failure ? probe.failure : reason);
        auto range = [&](const char* name, gpu::BufferRange r) {
            if (!r.bytes) return;
            append(" %s=%llx/%zu mapped=%u gpu_read=%u gpu_write=%u", name,
                   static_cast<unsigned long long>(r.address), r.bytes,
                   unsigned(mappings.owns_virtual(r.address, r.bytes)),
                   unsigned(engine.gpu_readable(r.address, r.bytes)),
                   unsigned(engine.gpu_writable(r.address, r.bytes)));
        };
        range("table", probe.table);
        const auto entry = (uint64_t(probe.pair[3] & 255) << 40) | (uint64_t(probe.pair[1]) << 8);
        append(" program=%08x,%08x", probe.pair[1], probe.pair[3]);
        if (entry) {
            unsigned matching = 0;
            shaders.for_each_shader([&](const auto& record, size_t size, auto header) {
                if (record.type || entry < record.code || entry - record.code >= size) return;
                if (!matching++) {
                    if (!probe.header.bytes) probe.header = {record.header,header.size()};
                    if (!probe.code.bytes) probe.code = {record.code,size};
                }
            });
            append(" covering=%u", matching);
        }
        range("header", probe.header);
        range("code", probe.code);
        append(" dispatch=%u,%u,%u,%08x threads=%u,%u,%u resources=%08x,%08x user=",
               dispatch[0],dispatch[1],dispatch[2],dispatch[3],probe.threads[0],probe.threads[1],
               probe.threads[2],probe.resource1,probe.resource2);
        for (size_t i = 0; i < probe.user.size(); ++i) {
            if (probe.present[i]) append("%08x,",probe.user[i]);
            else append("%s","--------,");
        }
        line[used++] = '\n';
        std::fwrite(line.data(), 1, used, out);
    } catch (...) {
        std::fputs("COMPUTE_PROBE reason=report_failed\n",out);
    }
}

// Diagnostic only, on the paused failing chain. Never change the submission,
// expose arbitrary user buffers, or replace the original failure.
inline bool dump_scoped_compute_isa(cpu::Engine& engine, const services::ScopedMap& mappings,
        const services::ScopedShader& shaders, uint64_t descriptor, const gpu::SubmissionCapture& capture,
        auto&& owned, const char* path = std::getenv("PS5_SCOPED_COMPUTE_ISA"),
        FILE* report = stderr) noexcept {
    if (!path || !*path) return false;
    ScopedComputeProbe probe;
    auto fail = [&](const char* reason) {
        report_compute_probe(report, engine, mappings, shaders, capture, probe, reason);
        return false;
    };
    try {
        if (capture.origin != gpu::Origin::live || capture.queue_id != 1 || !capture.sequence ||
            capture.commands.words.size() > gpu::max_submission_words) return fail("invalid_probe_capture");
        gpu::SubmissionCapture snapshot;
        snapshot.commands = capture.commands;
        auto checked = [&](uint64_t at, size_t size, bool code) {
            (code ? probe.code : probe.header) = {at, size};
            return owned(at, size, code);
        };
        std::vector<ScopedDispatchState> states;
        capture_scoped_state(engine, mappings, shaders, descriptor, snapshot, checked, &states, &probe);
        if (states.size() != 1) return fail("missing_dispatch");
        const auto& state = states.front();
        const auto* packet = snapshot.commands.words.data() + state.offset;
        const auto program = shaders.verified_program(engine.memory(), probe.pair, checked, &probe.failure);
        if (!program || program->record.type != 0) return fail("unverified_compute_program");
        const auto address = (uint64_t(probe.pair[3] & 255) << 40) | (uint64_t(probe.pair[1]) << 8);
        const auto offset = address - program->record.code;
        const auto it = std::ranges::find(snapshot.resources, program->record.code, &gpu::Resource::address);
        if (it == snapshot.resources.end() || it->bytes.size() != program->sizes.code ||
            offset >= it->bytes.size()) return fail("invalid_code_snapshot");
        if (!engine.gpu_readable(program->record.code, program->sizes.code)) return fail("code_not_gpu_readable");
        const auto size = std::min<size_t>(it->bytes.size() - offset, 64u * 1024);
        if (size % 4) return fail("unaligned_code_size");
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
        // Export only compute register/value pairs inside the verified
        // header. Never follow register values or include adjacent metadata.
        const auto hdr = std::ranges::find(snapshot.resources, program->record.header, &gpu::Resource::address);
        if (hdr != snapshot.resources.end() && scoped_shader_table(*hdr, probe.table.address, probe.table.bytes)) {
            text += "\nsh";
            const auto start = probe.table.address - hdr->address;
            for (size_t i = 0; i < std::min<size_t>(probe.table.bytes, 16 * 8); i += 8) {
                std::array<uint32_t, 2> pair;
                std::memcpy(pair.data(), hdr->bytes.data() + start + i, 8);
                if (pair[0] >= 0x200 && pair[0] < 0x280) {
                    word(pair[0]);
                    word(pair[1]);
                }
            }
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
    } catch (const gpu::Error& e) {
        return fail(e.reason);
    } catch (const std::runtime_error& e) {
        return fail(e.what());
    } catch (...) {
        return fail("unknown_error");
    }
}
}
