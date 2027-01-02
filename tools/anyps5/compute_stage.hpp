#pragma once

#include "compute_dispatch.hpp"
#include "capture_request.hpp"
#include "stage_compiler.hpp"

namespace compute_dispatch {

// Keep every borrowed span alive through the shared compiler call. The
// dispatch owns both the original registrations and the linked code.
inline auto compile(const Dispatch& d) {
    using namespace ShaderRecompiler;
    const auto& state = d.request.plan.dispatch;
    try {
        const auto& header = d.packet.resources.front();
        const auto entry = d.request.caller();
        const auto& code = d.calls.empty() ? d.request.programs.at(entry) : d.linked;
        const ShaderBinary binary{ShaderStage::Compute, entry, code, header.address,
                                  std::as_bytes(std::span(header.bytes))};
        std::vector<MemoryRegion> memory;
        for (const auto& r : d.packet.resources)
            memory.push_back({r.address, std::as_bytes(std::span(r.bytes))});

        // Pinned ShaderInputState::DecodeComputeStageInfo and
        // ShaderRegistry::DecodeFloatMode for type 0.
        const auto r1 = state.resource1, r2 = state.resource2;
        const ShaderComputeStageInfo compute{
            state.threads, ((r2 >> 15) & 511) * 128,
            {bool(r2 & 128), bool(r2 & 256), bool(r2 & 512)},
            bool(r2 & 1024), ((r2 >> 11) & 3) + 1, {}};
        const ShaderFloatMode mode{(r1 >> 12) & 255, bool(r1 & (1u << 21)),
                                   bool(r1 & (1u << 23)), bool(r1 & (1u << 26))};
        const GuestContext context{d.wave, 0, std::span(state.user).first(d.request.users()),
                                   compute, {}, {}, memory, mode, {}, {}};
        auto target = Target();
        target.subgroupSize = d.wave;
        if (state.threads[2] > target.maxWorkgroupSize[2] ||
            compute.ldsSizeDwords * 4 > target.maxWorkgroupSharedMemoryBytes)
            throw std::runtime_error("compute_target_limits");
        const RecompileRequest request{binary, context, target, {0, 0, 0, 128}, {}, false};
        const auto result = guest_shader::compile_stage(request);
        std::vector<bool> matched(d.writes.size());
        for (const auto& binding : result->bindings) {
            const bool image = binding.role == DescriptorRole::GuestImages;
            if (!image && binding.role != DescriptorRole::GuestBuffers) continue;
            const auto& written = image ? binding.imageWritten : binding.bufferWritten;
            const size_t width = image ? 8 : 4;
            if (written.size() != binding.count || binding.guestDescriptor.size() != width * binding.count)
                throw std::runtime_error("incomplete_compute_reflection");
            for (size_t i = 0; i < binding.count; ++i) {
                const auto descriptor = std::span(binding.guestDescriptor).subspan(i * width, width);
                const auto found = std::ranges::find_if(d.writes, [&](const Write& w) {
                    return bool(w.width) == image &&
                        std::ranges::equal(descriptor, context.userData.subspan(w.user, width));
                });
                const auto index = found - d.writes.begin();
                if (!written[i] || found == d.writes.end() || matched[index])
                    throw std::runtime_error("unexpected_compute_binding");
                matched[index] = true;
            }
        }
        if (std::ranges::find(matched, false) != matched.end())
            throw std::runtime_error("missing_compute_binding");
        return result;
    } catch (const std::exception& e) {
        throw std::runtime_error("compute compile packet=" + std::to_string(state.offset) + " " + e.what());
    }
}
}
