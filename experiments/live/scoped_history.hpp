#pragma once

#include "scoped_resources.hpp"
#include <cstdio>

namespace ps5::runtime::live_profile {
// Diagnostic only. The register banks are never inputs to execution or
// checkpoint serialization. Submission N+1 inherits only retired state.
class ScopedRegisterHistory {
    using Registers = ScopedResourceRegisters;
    using Paths = std::vector<Registers>;
    using Word = gpu::Word;

    bool enabled;
    std::optional<ScopedResourceState> retired, pending;

    static std::optional<Word> read(const Registers::Bank& bank, Word reg) {
        const auto it = bank.find(reg);
        if (it == bank.end()) return {};
        return it->second;
    }

    static void report(Word sequence, size_t offset, const Paths& paths, const Registers& local) {
        // Only the indexed offscreen formats handled by indexed_target.
        auto target = [](const Registers& state) {
            const auto info = read(state.cx, 0x31c);
            return info == 0x8828 || info == 0x10008024;
        };
        if (!std::ranges::any_of(paths, target)) return;
        std::fprintf(stderr, "indexed_history pending=%u draw=%zu paths=%zu branches=%s",
                     sequence, offset, paths.size(), paths.size() == 1 ? "single" : "uncertain");
        // Presence means a register write was observed. Absence is not
        // equivalent to zero. Do not dump shader users or guest addresses.
        auto field = [&](Registers::Bank Registers::*bank, Word base, Word reg) {
            if (read(local.*bank, reg)) return;
            const auto value = read(paths.front().*bank, reg);
            const bool agrees = std::ranges::all_of(paths, [&](const auto& path) {
                return read(path.*bank, reg) == value;
            });
            if (!agrees) std::fprintf(stderr, " %04x=uncertain", base + reg);
            else if (!value) std::fprintf(stderr, " %04x=absent", base + reg);
            else std::fprintf(stderr, " %04x=%08x", base + reg, *value);
        };
        for (Word reg : {0, 0x30e, 0x30f, 0x202, 0x2f9, 0x8c, 0x206, 0x80,
                         0x8d, 0x83, 0x81, 0x82, 0x90, 0x91})
            field(&Registers::cx, 0xa000, reg);
        for (Word reg : {0x24b, 0x262}) field(&Registers::uc, 0xc000, reg);
        std::fputc('\n', stderr);
    }

    void stop(const char* reason) noexcept {
        enabled = false;
        pending.reset();
        std::fprintf(stderr, "indexed_history uncertain=%s\n", reason);
    }

public:
    ScopedRegisterHistory(bool requested, bool fresh) noexcept : enabled(requested) {
        if (enabled && !fresh) stop("missing_queue_prefix");
    }

    void submit(cpu::Engine& engine, const services::ScopedMap& mappings,
                const services::ScopedShader& shaders, gpu::SubmissionCapture& capture) noexcept {
        if (!enabled) return;
        try {
            if (capture.queue_id != 1 || pending) return stop("unexpected_submission");
            if (retired) pending = std::move(retired);
            else pending.emplace();
            resource_detail::Snapshotter(engine, mappings, capture, shaders, *pending, nullptr)
                .observe_registers([&](size_t offset, const Paths& paths, const Registers& local) {
                    report(capture.sequence, offset, paths, local);
                });
        } catch (const gpu::Error& error) {
            stop(error.reason);
        } catch (...) {
            stop("register_scan_failed");
        }
    }

    void retire() noexcept {
        if (pending) {
            retired = std::move(pending);
            pending.reset();
        }
    }
};
}
