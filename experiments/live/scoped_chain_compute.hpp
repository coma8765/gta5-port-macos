#pragma once

#include "scoped_chain.hpp"
#include "scoped_wave_dispatch.hpp"
#include "scoped_gpu_failure.hpp"
#include "scoped_release.hpp"

namespace ps5::runtime::live_profile {

struct ScopedChainCompute {
    gpu::SubmissionCapture capture;
    size_t first{};
    ScopedDispatchState dispatch{};
    ScopedWaveProgram program{};
    struct Interleaved {
        size_t first;
        ScopedDispatchState dispatch;
        ScopedWaveProgram program{};
    };
    std::optional<Interleaved> interleaved;
};

// A self-contained prefix has barriers, compute SH state, a direct dispatch
// and a render wait. Never search within another packet's payload.
inline std::optional<ScopedChainCompute> prepare_chain_compute(cpu::Engine& engine,
        const services::ScopedMap& mappings, const services::ScopedShader& shaders,
        uint64_t descriptor, const gpu::SubmissionCapture& capture, const ScopedCommandChain& chain,
        ScopedQueueRegisters& pending, auto&& owned) {
    const auto words = std::span(capture.commands.words);
    size_t first = 0;
    while (first < words.size()) {
        const auto h = words[first];
        if (h != 0xc0004600 && h != 0xc0004200 && h != 0xc0065800 && h != 0xc0064900 &&
            h != 0xc0027904 && h != 0xc0053c00 && h != 0xc0017904) break;
        const size_t n = ((h >> 16) & 0x3fff) + 2;
        if (n > words.size() - first) return std::nullopt;
        first += n;
    }
    size_t at = first;
    while (at < words.size()) {
        const auto h = words[at];
        if (h != 0xc0036300 && (h & 0xc000ffffu) != 0xc0007600) break;
        const size_t n = ((h >> 16) & 0x3fff) + 2;
        if (n > words.size() - at) return std::nullopt;
        at += n;
    }
    if (at == words.size() || words[at] != 0xc0031500) return std::nullopt;

    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_scoped_compute_prefix");
    };
    try {
        require(first < at && words.size() - at >= 9 && words[at+1] && words[at+2] && words[at+3] &&
                words[at+4] == 0x41 && words[at+5] == 0xc0021018 && capture.resources.empty());
        // Never let the compute scanner follow a trailing REWIND or jump.
        ScopedChainCompute plan{capture, first};
        plan.capture.commands.words.resize(at + 5);
        std::vector<ScopedDispatchState> states;
        capture_scoped_state(engine, mappings, shaders, descriptor, plan.capture, owned, &states);
        require(states.size() == 1 && states[0].offset == at);
        plan.dispatch = states.front();
        // Only compute registers. An unmodelled write to graphics state
        // cannot be discarded. Whole-resource kernels start at group zero.
        auto next = pending;
        auto registers = [&](auto& work) {
            auto setup = [&](uint32_t reg, uint32_t value) {
                work.program.observe(reg, value);
                // AnyPS5 Command/src/Memset.cpp emits a shader checksum,
                // RSRC3 without shared VGPRs and full thread masks. A partial
                // mask or shared register allocation needs a different executor.
                require((reg >= 0x204 && reg <= 0x206 && !value) || (reg >= 0x207 && reg <= 0x209) ||
                        reg == 0x20c || reg == 0x20d || reg == 0x212 || reg == 0x213 ||
                        ((reg == 0x216 || reg == 0x217) && value == UINT32_MAX) ||
                        (reg == 0x228 && !value) || reg == 0x22a ||
                        (reg >= 0x240 && reg < 0x250));
            };
            for (size_t i = work.first; i < work.dispatch.offset;) {
                const auto n = ((words[i] >> 16) & 0x3fff) + 2;
                const auto packet = words.subspan(i, n);
                if (packet[0] == 0xc0036300) {
                    const auto address = packet[1] | (uint64_t(packet[2]) << 32);
                    const auto bytes = scoped_chain_table(plan.capture, address, size_t(packet[4]) * 8);
                    for (size_t j = 0; j < bytes.size(); j += 8) {
                        std::array<uint32_t, 2> pair;
                        std::memcpy(pair.data(), bytes.data() + j, 8);
                        setup(pair[0], pair[1]);
                    }
                } else {
                    for (size_t j = 2; j < n; ++j) setup(packet[1] + j - 2, packet[j]);
                }
                i += n;
            }
            for (size_t i = 0; i < work.dispatch.present.size(); ++i) {
                if (!work.dispatch.present[i]) continue;
                next.words[i] = work.dispatch.user[i];
                next.present[i] = true;
            }
        };
        registers(plan);

        // A second dispatch must carry its own contiguous compute bindings.
        // Scan packet boundaries only. The chain parser below the planner
        // requires the setup to start exactly between two draws.
        size_t start = at + 9;
        for (size_t i = start; i < words.size();) {
            const auto h = words[i];
            const size_t n = 2 + ((h >> 16) & 0x3fff);
            if (h >> 30 != 3 || n > words.size() - i) break;
            if (h == 0xc0005900 || h == 0xc004105c) break;
            if (h == 0xc0031500) {
                at = i;
                require(start < i && words[i+1] && words[i+2] && words[i+3] &&
                        (words[i+4] == 0x41 || words[i+4] == 0x61));
                auto part = capture;
                part.commands.address += start * 4;
                part.commands.words.assign(words.begin()+start, words.begin()+i+n);
                states.clear();
                capture_scoped_state(engine, mappings, shaders, descriptor, part, owned, &states);
                require(states.size() == 1 && states.front().offset == i-start);
                states.front().offset = i;
                // The same shader or input can be bound twice. Only coalesce
                // byte-identical snapshots. Validate the union against the
                // entire terminal and every earlier segment before staging.
                for (auto& r : part.resources)
                    if (std::ranges::find(plan.capture.resources, r) == plan.capture.resources.end())
                        plan.capture.resources.push_back(std::move(r));
                auto& work = plan.interleaved.emplace(start,states.front());
                registers(work);
                break;
            }
            i += n;
            if (h != 0xc0036300 && (h & 0xc000ffffu) != 0xc0007600) start = i;
        }
        // Keep the original resource-free for a later REWIND. The journal
        // sees every command word and all immutable compute inputs.
        plan.capture.commands.words = capture.commands.words;
        gpu::validate_submission(plan.capture);
        for (const auto& r : plan.capture.resources) {
            auto disjoint = [&](uint64_t base, size_t bytes) {
                return base >= r.address ? base - r.address >= r.bytes.size() : r.address - base >= bytes;
            };
            for (const auto& parent : chain.parents)
                require(disjoint(parent.address, parent.words.size() * 4));
            for (auto range : chain.consumed) require(disjoint(range.address, range.bytes));
        }
        pending = next;
        return plan;
    } catch (...) {
        trace_gpu_failure(capture.sequence, chain.continuation, false, 0, words, at,
                          "scoped_chain_compute.hpp", __LINE__);
        throw;
    }
}
}
