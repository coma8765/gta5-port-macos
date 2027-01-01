#pragma once
#include "../gpu/capture_stream.hpp"
#include "scoped_resources.hpp"
#include "runtime/agc_submission.hpp"
#include "services/video_buffers.hpp"
#include <cstdio>

namespace ps5::runtime::live_profile {
class ScopedCapture {
    gpu::stream::Writer writer;
    std::map<uint32_t, ScopedResourceState> registers;
    // Read inputs before execution. Publish only after queue acceptance.
    struct Pending {
        gpu::SubmissionCapture capture;
        ScopedResourceState state;
        CapturedResources ranges;
        std::optional<gpu::OfflineDisplay> display;
        bool fresh;
        std::vector<uint64_t> clocks;
    };
    std::optional<Pending> pending;
    struct Rejection {
        std::string stage, reason;
        std::optional<gpu::SubmissionCapture> root;
    };
    std::optional<Rejection> rejection;
    bool combined, stopped{}, limited{}, published{};
    // Only wrap private diagnostic work. Never retry or suppress a guest operation.
    void record(auto&& operation) {
        if (stopped || limited) return;
        try { operation(); }
        catch (...) {
            if (!combined) throw;
            stopped = true;
            pending.reset();
            std::fputs("gpu_capture_incomplete=1\n", stderr);
        }
    }
public:
    static constexpr size_t native_limit = size_t{512} << 20;
    explicit ScopedCapture(const char* path, size_t limit = SIZE_MAX, bool gap = false)
        : writer(path, limit, gap), combined(limit != SIZE_MAX) {}
    void stage(cpu::Engine& engine, uint64_t descriptor, const services::ScopedMap& mappings,
                const services::ScopedShader& shaders, const gpu::SubmissionCapture& original,
                const services::VideoBuffers::Registration* registration,
                bool fresh_graphics = false) {
        record([&] {
            // Enrich a private copy. Neither replay coverage nor capture limits
            // change the command buffer passed to the runtime for retirement.
            auto copy = original;
            std::optional<gpu::OfflineDisplay> display;
            // OfflineDisplay cannot describe a separate DCC plane.
            if (registration && !registration->compressed()) {
                auto attr = std::bit_cast<std::array<uint32_t, 20>>(registration->attribute);
                display = gpu::OfflineDisplay{registration->handle, attr[3], attr[4], registration->addresses,
                                              attr[1], attr[5], attr[8], registration->start};
            }
            const auto* active = display ? &*display : nullptr;
            ScopedResourceState state;
            if (auto it = registers.find(copy.queue_id); it != registers.end()) state = it->second;
            auto ranges = capture_resources(engine, mappings, copy, shaders, &state, active);
            validate_agc_submission(engine, copy, descriptor);
            for (const auto& resource : ranges.overflow)
                exclude_agc_descriptor(descriptor, resource.address, resource.bytes.size());
            pending = Pending{std::move(copy), std::move(state), std::move(ranges), display, fresh_graphics};
        });
    }
    // A synchronous journal cannot describe work on a second queue
    // while the first waits. Seal just the prefix, with no false retirement.
    void deferred_compute() {
        record([&] {
            writer.limit();
            pending.reset();
            limited = true;
            std::fputs("gpu_capture_incomplete=1 reason=deferred_compute\n", stderr);
        });
    }
    void publish() {
        published = false;
        record([&] {
            auto& p = pending.value();
            if (!writer.submit(p.capture, p.ranges.overflow, p.ranges.missing,
                               p.display ? &*p.display : nullptr, p.fresh)) {
                limited = true;
                pending.reset();
                std::fputs("gpu_capture_incomplete=1 reason=capture_limit\n", stderr);
                return;
            }
            for (auto tick : p.clocks) writer.clock(tick);
            registers[p.capture.queue_id] = std::move(p.state);
            pending.reset();
        });
    }
    void suspend(uint32_t serial) { record([&] { writer.suspend(1, serial); }); }
    void clock(uint64_t tick) {
        record([&] {
            if (pending) {
                if (combined && pending->clocks.size() >= gpu::max_submission_words)
                    throw std::runtime_error("capture_clock_limit");
                pending->clocks.push_back(tick);
            } else writer.clock(tick); // resumed REWIND
        });
    }
    void retire() {
        published = false; // Includes a resumed REWIND.
        record([&] { writer.retire(); });
    }
    // Readback may still fail after commit even when recording has stopped.
    void committed() noexcept { published = true; }
    // Called only at a proven pre-commit rejection boundary. A failed readback,
    // publication, deadline or CPU exit can also leave pending populated.
    void reject(std::string_view stage, std::string_view reason,
                const gpu::SubmissionCapture* root = nullptr) noexcept {
        if (stopped || rejection || published) return;
        try {
            using gpu::stream::diagnostic_token;
            rejection.emplace(Rejection{std::string(diagnostic_token(stage) ? stage : "unknown"),
                                        std::string(diagnostic_token(reason) ? reason : "unknown"), {}});
            if (!limited && !pending && root) rejection->root = *root;
        } catch (...) {} // Diagnostics must preserve the original exception.
    }
    void finish() {
        if (stopped) return; // Leave a partial index unsealed and unusable.
        writer.finish();
        if (!rejection) return;
        const auto& r = *rejection;
        try {
            if (pending) {
                const auto& p = *pending;
                writer.rejected(r.stage, r.reason, &p.capture, true, p.ranges.overflow,
                                p.ranges.missing, p.display ? &*p.display : nullptr, p.fresh, p.clocks);
            } else writer.rejected(r.stage, r.reason, r.root ? &*r.root : nullptr);
        } catch (...) {
            // Invalid or over-budget snapshots cannot certify replay.
            if (pending) {
                try { writer.rejected(r.stage, r.reason, &pending->capture); return; }
                catch (...) {}
            }
            try { writer.rejected(r.stage, r.reason); } catch (...) {}
        }
    }
};

// Scope observation to the AGC call, never the outer CPU/session exception handler.
inline decltype(auto) observe_submission(std::optional<ScopedCapture>& stream, std::string_view phase,
                                         const gpu::SubmissionCapture* root, auto&& operation) {
    if (!stream) return operation();
    try {
        return operation();
    } catch (const gpu::Error& e) {
        stream->reject(e.stage ? e.stage : "capture", e.reason, root);
        throw;
    } catch (const std::runtime_error& e) {
        const std::string_view reason = e.what();
        if (reason != "deadline" && reason != "cancelled" && !reason.ends_with("_rollback_failed"))
            stream->reject(phase, reason, root);
        throw;
    }
}
}
