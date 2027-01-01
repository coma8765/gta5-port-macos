#pragma once

#include "scoped_compute_request.hpp"
#include "../gpu/save.hpp"
#include <cstdio>
#include <cstdlib>

namespace ps5::runtime::live_profile {

// Only inspect registered shader extents on the paused, ready queue. A user
// word is never authority to read memory. The offline frontend must still
// prove that a particular call reads this pair in the selected wave mode.
inline void capture_compute_request(cpu::Engine& engine, const services::ScopedShader& shaders,
        const gpu::SubmissionCapture& packet, uint64_t descriptor, auto&& owned, auto&& ready) noexcept {
    const auto path = std::getenv("PS5_SCOPED_COMPUTE_REQUEST");
    if (!path || !*path) return;
    try {
        if (!ready()) return;
        const auto request = ScopedComputeRequest::verify(packet);
        auto snapshot = packet;
        for (unsigned reg = 0; reg + 1 < request.users(); reg += 2) {
            const auto target = request.pointer(reg);
            if (!target || target % 256 || target >> 48 || target == request.caller() ||
                std::ranges::find(snapshot.resources, target, &gpu::Resource::address) != snapshot.resources.end())
                continue;
            size_t matches = 0;
            shaders.for_each_shader([&](const auto& record, size_t size, auto) {
                if (target >= record.code && target - record.code < size) ++matches;
            });
            if (!matches) continue;
            if (matches != 1) throw std::runtime_error("ambiguous_compute_target");
            const services::Shader::ProgramPair pair{0x20c, uint32_t(target >> 8), 0x20d, uint32_t(target >> 40)};
            std::vector<uint8_t> header;
            const char* reason = nullptr;
            const auto bound = shaders.verified_program(engine.memory(), pair, owned, &reason, &header);
            if (!bound) throw std::runtime_error(reason);
            if (bound->record.type || bound->record.code != target || bound->sizes.code > 65536 ||
                !engine.gpu_readable(target, bound->sizes.code))
                throw std::runtime_error("invalid_compute_target");
            snapshot.resources.push_back({bound->record.header, std::move(header)});
            snapshot.resources.push_back({target, std::vector<uint8_t>(bound->sizes.code)});
            if (engine.memory().read(target, snapshot.resources.back().bytes) != cpu::CopyResult::ok)
                throw std::runtime_error("unreadable_compute_target");
        }
        // Reject aliases and changes between the ownership checks and export,
        // including the caller already snapshotted by the queue.
        const auto bytes = ScopedComputeRequest::encode(snapshot);
        for (const auto& resource : snapshot.resources) {
            if (resource.address < descriptor + 16 && descriptor < resource.address + resource.bytes.size())
                throw std::runtime_error("aliased_compute_descriptor");
            std::vector<uint8_t> current(resource.bytes.size());
            if (engine.memory().read(resource.address, current) != cpu::CopyResult::ok || current != resource.bytes)
                throw std::runtime_error("stale_compute_resource");
        }
        gpu::save_capture(path, bytes);
    } catch (const gpu::Error& error) {
        std::fprintf(stderr, "COMPUTE_REQUEST reason=%s\n", error.reason);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "COMPUTE_REQUEST reason=%.80s\n", error.what());
    } catch (...) {
        std::fputs("COMPUTE_REQUEST reason=capture_failed\n", stderr);
    }
}
}
