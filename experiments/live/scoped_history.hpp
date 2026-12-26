#pragma once

#include "scoped_resources.hpp"
#include "checkpoint/archive.hpp"
#include "gpu/indexed_queue.hpp"
#include <cstdio>
#include <functional>

namespace ps5::runtime::live_profile {
// Gate queue-initial assumptions against earlier retired submissions.
// An older checkpoint without a queue prefix cannot satisfy this proof.
class ScopedRegisterHistory {
    using Registers = ScopedResourceRegisters;
    using Paths = std::vector<Registers>;
    using Word = gpu::Word;

    bool enabled, trace;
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

    static void require(bool valid) {
        if (!valid) throw std::runtime_error("checkpoint_invalid_register_history");
    }

    // Use a bounded count and canonical ascending slot order before map
    // allocation. CX, UC and SH contain bank-relative 10-bit offsets.
    static void bank(checkpoint::Archive& ar, Registers::Bank& values) {
        require(values.size() <= 0x400);
        Word count = Word(values.size());
        ar(count);
        require(count <= 0x400);
        if (ar.loading()) {
            for (Word i = 0; i < count; ++i) {
                Word slot{}, value{};
                ar(slot, value);
                require(slot < 0x400 && (values.empty() || values.rbegin()->first < slot));
                values.emplace_hint(values.end(), slot, value);
            }
        } else {
            for (const auto& [key, data] : values) {
                Word slot = key, value = data;
                require(slot < 0x400);
                ar(slot, value);
            }
        }
    }

public:
    // A prior graphics fill may coexist with a pending compute job. Its
    // writes must still be checked for overlap at retirement.
    std::optional<gpu::BufferRange> depth_fill{};

    ScopedRegisterHistory(bool requested, bool fresh, bool verbose = false) noexcept : enabled(requested), trace(verbose) {
        if (enabled && !fresh) stop("missing_queue_prefix");
    }

    // Last visitor in the archive. Its existing SHA-256 covers the entire
    // trailer, including the binding to the graphics queue serial (suspends
    // consume serials too) and the global number of successful submissions.
    void checkpoint(checkpoint::Archive& ar, bool shader_store, Word serial, uint64_t submissions,
                    bool waiting = false, const std::function<void()>& visit_wait = {}) {
        if (!ar.loading() && !shader_store) {
            require(!waiting && !depth_fill);
            return;
        }
        require(!pending);
        if (ar.load_at_end()) {
            retired.reset();
            depth_fill.reset();
            if (enabled && (submissions || serial)) stop("missing_queue_prefix");
            return;
        }
        if (!ar.loading()) require(enabled);
        constexpr Word tag = 0x48524753; // SGRH
        Word marker = tag, version = depth_fill ? (waiting ? 4 : 3) : (waiting ? 2 : 1), position = serial;
        uint64_t completed = submissions;
        ar(marker, version, position, completed);
        require(marker == tag && version >= 1 && version <= 4 &&
                position == serial && completed == submissions);
        const bool has_wait = version == 2 || version == 4;
        const bool has_fill = version == 3 || version == 4;
        if (has_wait) require(shader_store && visit_wait);
        if (has_fill) require(shader_store && serial && submissions && (!waiting || has_wait));
        ScopedResourceState staged;
        auto& paths = !ar.loading() && retired ? retired->paths : staged.paths;
        Word count = Word(paths.size());
        ar(count);
        require(count && count <= ScopedResourceState::max_paths);
        if (ar.loading()) paths.resize(count);
        for (auto& path : paths) {
            bank(ar, path.sh);
            bank(ar, path.cx);
            bank(ar, path.uc);
            bool saved = path.saved.has_value();
            ar(saved);
            if (saved) {
                if (ar.loading()) path.saved.emplace();
                bank(ar, *path.saved);
            }
            // The register-only observer skips index/base commands.
            if (ar.loading()) {
                if (const auto type = read(path.uc, 0x243)) path.index_type = *type & 3;
            }
        }
        if (!serial || !submissions) require(count == 1 && paths.front() == Registers{});
        if (has_wait) visit_wait();
        std::optional<gpu::BufferRange> fill;
        if (has_fill) {
            uint64_t address = ar.loading() ? 0 : depth_fill->address;
            uint64_t bytes = ar.loading() ? 0 : depth_fill->bytes;
            ar(address,bytes);
            constexpr uint64_t alignment = 32 * 1024, limit = uint64_t{1} << 48;
            require(address && bytes && !(address % alignment) && !(bytes % alignment) &&
                    bytes <= 128 * 1024 * 1024 && address <= limit - bytes);
            fill = gpu::BufferRange{address,static_cast<size_t>(bytes)};
        }
        if (ar.loading()) {
            require(ar.load_at_end());
            for (auto it = paths.begin(); it != paths.end(); ++it)
                require(std::find(paths.begin(), it, *it) == it);
            retired = std::move(staged);
            depth_fill = fill;
        }
    }

    void submit(cpu::Engine& engine, const services::ScopedMap& mappings,
                const services::ScopedShader& shaders, gpu::SubmissionCapture& capture) noexcept {
        if (!enabled) return;
        try {
            if (capture.queue_id != 1 || pending) return stop("unexpected_submission");
            if (retired) pending = *retired;
            else pending.emplace();
            resource_detail::Snapshotter(engine, mappings, capture, shaders, *pending, nullptr)
                .observe_registers([&](size_t offset, const Paths& paths, const Registers& local) {
                    if (trace) report(capture.sequence, offset, paths, local);
                });
        } catch (const gpu::Error& error) {
            stop(error.reason);
        } catch (...) {
            stop("register_scan_failed");
        }
    }

    // SH may be inherited. A caller using this check must establish
    // PixelProgramSkipped and authenticate the export-only primitive.
    void check_depth_entry() const {
        if (!enabled || !pending) throw std::runtime_error("missing_offscreen_queue_history");
        if (!retired) return;
        for (const auto& path : retired->paths)
            if (path.saved)
                throw gpu::Error{"unproven_depth_shader_state",0};
    }

    void check_defaults(const gpu::IndexedQueue& queue) const {
        if (!enabled || !pending) throw std::runtime_error("missing_offscreen_queue_history");
        if (!retired) return;
        for (const auto& path : retired->paths) {
            for (const auto& step : queue.steps) {
                auto check = [&](const auto& registers, const Registers::Bank& bank, Word base,
                                 Word reg, Word initial) {
                    if (!gpu::register_value(registers, base + reg) && read(bank, reg).value_or(initial) != initial)
                        throw gpu::Error{"inherited_offscreen_state",0,base + reg,4};
                };
                if (const auto* grid = std::get_if<gpu::GridStep>(&step)) {
                    for (Word reg = 0x204; reg <= 0x206; ++reg)
                        check(grid->registers,path.sh,0x2c00,reg,0);
                } else if (const auto* draw = std::get_if<gpu::IndexedDrawStep>(&step)) {
                    check(draw->registers,path.uc,0xc000,0x24b,0);
                    // Only optional slots use initial values. Required slots
                    // still have to be established by this submission.
                    constexpr Word defaults[][2] = {
                        {0,0},{0x30e,UINT32_MAX},{0x30f,UINT32_MAX},{0x202,0xcc0010},
                        {0x2f9,0x2d},{0x8c,0xaa99aaaa},{0x206,0x43f},{0x80,0},{0x8d,0},
                        {0x83,0xffff},{0x81,0x80000000},{0x82,0x40004000},
                        {0x90,0x80000000},{0x91,0x40004000}};
                    for (auto& [reg,value] : defaults)
                        check(draw->registers,path.cx,0xa000,reg,value);
                }
            }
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
