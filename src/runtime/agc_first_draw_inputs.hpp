#pragma once

#include "gpu/first_draw_inputs.hpp"
#include "runtime/agc_dynamic_capture.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <cstdlib>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

namespace ps5::runtime {

struct ScalarCaptureFailure {
    const char* reason{};
    gpu::Address address{};
    std::size_t bytes{};
};

struct FirstDrawCaptureResult {
    gpu::SubmissionCapture capture;
    std::optional<ScalarCaptureFailure> failure;
    std::optional<ScalarCaptureFailure> prefix_failure{};
};

namespace first_draw_capture_detail {
inline bool overlaps(gpu::Address left, std::size_t left_bytes,
                     gpu::Address right, std::size_t right_bytes) {
    return left_bytes && right_bytes && left <= UINT64_MAX - left_bytes &&
           right <= UINT64_MAX - right_bytes && left < right + right_bytes &&
           right < left + left_bytes;
}

inline void validate_authority(cpu::Engine& engine, const services::DirectMemory& direct,
                               const gpu::SubmissionCapture& capture,
                               const DynamicAgcState& state,
                               const DynamicVertexAuthority& authority) {
    const auto& baseline = state.baseline();
    const auto& draw = state.last_draw();
    if (!baseline || !draw || baseline->generation != state.generation() ||
        draw->generation != state.generation() || baseline->dcb != draw->dcb ||
        authority.dcb != baseline->dcb || authority.generation != state.generation() ||
        authority.bottom != baseline->bottom || authority.top != baseline->top ||
        authority.up != baseline->bottom + capture.commands.words.size() * sizeof(gpu::Word) ||
        authority.down < authority.bottom || authority.down > authority.top ||
        capture.origin != gpu::Origin::live || capture.commands.address != authority.bottom ||
        !capture.commands.address || !capture.commands.words.size())
        throw gpu::Error{"unverified_dcb", 0};
    const auto bytes = capture.commands.words.size() * sizeof(gpu::Word);
    const auto dcb_bytes = authority.top - authority.bottom;
    if (bytes > gpu::max_submission_bytes || dcb_bytes > gpu::max_submission_bytes ||
        !direct.mapped(authority.bottom, dcb_bytes) ||
        !direct.gpu_contains(authority.bottom, dcb_bytes) ||
        !engine.gpu_readable(authority.bottom, dcb_bytes))
        throw gpu::Error{"unverified_dcb", 0, authority.bottom, bytes, "metadata"};

    std::array<uint8_t, 32> descriptor_bytes{};
    if (engine.memory().read(authority.dcb, descriptor_bytes) != cpu::CopyResult::ok)
        throw gpu::Error{"unverified_dcb", 0, authority.dcb, descriptor_bytes.size(), "metadata"};
    const auto descriptor = std::bit_cast<std::array<uint64_t, 4>>(descriptor_bytes);
    if (descriptor[0] != authority.bottom || descriptor[1] != authority.top ||
        descriptor[2] != authority.up || descriptor[3] != authority.down ||
        descriptor[0] > descriptor[2] || descriptor[2] > descriptor[3] ||
        descriptor[3] > descriptor[1])
        throw gpu::Error{"unverified_dcb", 0, authority.dcb, descriptor_bytes.size(), "metadata"};

    std::vector<uint32_t> live(capture.commands.words.size());
    if (engine.memory().read(authority.bottom,
                             {reinterpret_cast<uint8_t*>(live.data()), bytes}) != cpu::CopyResult::ok ||
        live != capture.commands.words)
        throw gpu::Error{"stale_command_capture", 0, authority.bottom, bytes, "metadata"};
    if (!draw->dcb || draw->dcb != authority.dcb || draw->draw_end > authority.up ||
        draw->draw_end < draw->draw_packet)
        throw gpu::Error{"unverified_draw", 0, draw->draw_packet, 0, "metadata"};
}

inline bool scalar_kind(gpu::FirstDrawDependencyKind kind) {
    using enum gpu::FirstDrawDependencyKind;
    return kind == fragment_parameters || kind == fragment_phase ||
           kind == fragment_color || kind == fragment_filter_step;
}

inline void commit_phase_prefix(gpu::SubmissionCapture& staged, std::size_t index, gpu::Resource expanded) {
    const auto* option = std::getenv("PS5_EXPERIMENT_CAPTURE_PREFIX_SWAP");
    if (option && std::string_view(option) == "1") {
        // Only this private staged resource changes. Preserve the scalar snapshot
        // for the caller's diagnostic fallback on any validation failure.
        static_assert(std::is_nothrow_swappable_v<gpu::Resource>);
        std::swap(staged.resources[index], expanded);
        try {
            gpu::validate_submission(staged, gpu::runtime_layout(staged.origin));
        } catch (...) {
            std::swap(staged.resources[index], expanded);
            throw;
        }
        return;
    }
    auto candidate = staged;
    candidate.resources[index] = std::move(expanded);
    gpu::validate_submission(candidate, gpu::runtime_layout(candidate.origin));
    staged = std::move(candidate);
}

// Extend the already verified scalar read to the descriptor base for a
// compiler backend that binds a contiguous storage-buffer range. The image
// remains a replay dependency when SurfaceHistory proves a prior clear.
inline void capture_phase_prefix(cpu::Engine& engine, const services::DirectMemory& direct,
                                 gpu::SubmissionCapture& staged,
                                 const gpu::FirstDrawInputs& plan,
                                 std::span<const gpu::BufferRange> protected_ranges,
                                 std::span<const gpu::draw_detail::FillWrite> writes) {
    const auto phase = std::ranges::find(plan.dependencies,
        gpu::FirstDrawDependencyKind::fragment_phase, &gpu::FirstDrawDependency::kind);
    if (phase == plan.dependencies.end()) return;
    if (!plan.fragment_phase_prefix)
        throw gpu::Error{"fragment_phase_prefix_prior_write_unresolved", plan.draw_offset,
                         phase->address, phase->bytes, "resource"};
    const auto [address, bytes] = *plan.fragment_phase_prefix;
    const auto error = [&] {
        return gpu::Error{"unverified_fragment_phase_prefix", plan.draw_offset, address, bytes, "resource"};
    };
    if (!direct.gpu_contains(address, bytes) || !engine.gpu_readable(address, bytes))
        throw error();
    for (const auto& range : protected_ranges)
        if (overlaps(address, bytes, range.address, range.bytes)) throw error();
    for (const auto& write : writes)
        if (gpu::fill_overlaps(write.extent, address, bytes)) throw error();

    auto scalar = staged.resources.end();
    std::size_t total = 0;
    for (auto it = staged.resources.begin(); it != staged.resources.end(); ++it) {
        total += it->bytes.size();
        if (!overlaps(address, bytes, it->address, it->bytes.size())) continue;
        if (it->address <= address && bytes <= it->bytes.size() &&
            address - it->address <= it->bytes.size() - bytes) {
            const auto expected = std::span(it->bytes).subspan(address - it->address, bytes);
            std::vector<uint8_t> live(bytes);
            if (engine.memory().read(address, live) != cpu::CopyResult::ok ||
                !std::ranges::equal(expected, live))
                throw gpu::Error{"stale_fragment_phase_prefix", plan.draw_offset, address, bytes, "resource"};
            return;
        }
        if (it->address != phase->address || it->bytes.size() != phase->bytes ||
            scalar != staged.resources.end())
            throw error();
        scalar = it;
    }
    if (scalar == staged.resources.end() ||
        total - scalar->bytes.size() > gpu::max_submission_bytes - bytes)
        throw error();

    gpu::Resource expanded{address, std::vector<uint8_t>(bytes)};
    if (engine.memory().read(address, expanded.bytes) != cpu::CopyResult::ok ||
        !std::ranges::equal(scalar->bytes, std::span(expanded.bytes).subspan(
            scalar->address - address, scalar->bytes.size())))
        throw error();
    commit_phase_prefix(staged, scalar - staged.resources.begin(), std::move(expanded));
}

inline gpu::SubmissionCapture capture_impl(
        cpu::Engine& engine, const services::DirectMemory& direct,
        const gpu::SubmissionCapture& capture, uint64_t dcb_top,
        const DynamicAgcState& state, const DynamicVertexAuthority& authority,
        std::optional<ScalarCaptureFailure>& prefix_failure, bool full_fragment_phase_view,
        gpu::WindowOffset initial_window_offset, bool reuse_shader_proof,
        std::optional<gpu::FrameCommands>* paused_frame,
        std::span<const gpu::CapturedLinearImage> captured_linear) {
    if (authority.top != dcb_top)
        throw gpu::Error{"unverified_dcb", 0};
    validate_authority(engine, direct, capture, state, authority);
    const auto* frame = paused_frame && *paused_frame ? &**paused_frame : nullptr;
    const auto plan = gpu::first_draw_inputs(capture, full_fragment_phase_view, initial_window_offset, captured_linear, frame);

    std::vector<gpu::Snapshot> snapshots;
    snapshots.reserve(capture.resources.size());
    for (const auto& resource : capture.resources)
        snapshots.push_back({resource.address, resource.bytes});

    const auto fill_writes = gpu::draw_detail::collect_geometry_fill_writes(
        capture, reuse_shader_proof, paused_frame, cpu::arm_native_active(engine));
    std::vector<gpu::BufferRange> protected_ranges;
    protected_ranges.push_back({authority.bottom, authority.top - authority.bottom});
    protected_ranges.push_back({capture.commands.address,
                                capture.commands.words.size() * sizeof(gpu::Word)});
    if (!capture.vertex.words.empty())
        protected_ranges.push_back({capture.vertex.address,
                                    capture.vertex.words.size() * sizeof(gpu::Word)});
    if (!capture.fragment.words.empty())
        protected_ranges.push_back({capture.fragment.address,
                                    capture.fragment.words.size() * sizeof(gpu::Word)});
    for (const auto& write : fill_writes)
        protected_ranges.push_back({write.extent.address, write.extent.size});
    for (const auto& dependency : plan.dependencies)
        if (!scalar_kind(dependency.kind))
            protected_ranges.push_back({dependency.address, dependency.bytes});

    struct Pending { gpu::Address address; std::size_t bytes; };
    gpu::DrawRequirements scalar_plan;
    std::vector<Pending> pending;
    std::size_t staged_bytes = 0;
    std::size_t existing_bytes = 0;
    for (const auto& resource : capture.resources) {
        if (existing_bytes > gpu::max_submission_bytes ||
            resource.bytes.size() > gpu::max_submission_bytes - existing_bytes)
            throw gpu::Error{"first_draw_scalar_budget", 0, resource.address,
                             resource.bytes.size(), "resource"};
        existing_bytes += resource.bytes.size();
    }
    for (const auto& dependency : plan.dependencies) {
        if (!scalar_kind(dependency.kind)) continue;
        if (!dependency.address || !dependency.bytes ||
            dependency.bytes > gpu::max_submission_bytes - staged_bytes)
            throw gpu::Error{"first_draw_scalar_budget", 0, dependency.address, dependency.bytes,
                             "resource"};
        for (const auto& range : protected_ranges)
            if (overlaps(dependency.address, dependency.bytes, range.address, range.bytes))
                throw gpu::Error{"first_draw_scalar_alias", 0, dependency.address, dependency.bytes,
                                 "resource"};

        bool intersects = false;
        bool contained = false;
        for (const auto& resource : capture.resources) {
            intersects |= overlaps(dependency.address, dependency.bytes,
                                    resource.address, resource.bytes.size());
            contained |= resource.address <= dependency.address &&
                     dependency.bytes <= resource.bytes.size() &&
                     dependency.address - resource.address <= resource.bytes.size() - dependency.bytes;
        }
        if (intersects && !contained)
            throw gpu::Error{"first_draw_scalar_alias", 0, dependency.address, dependency.bytes,
                             "resource"};
        scalar_plan.ranges.push_back({dependency.address, dependency.bytes, contained});
        if (contained) {
            if (!direct.gpu_contains(dependency.address, dependency.bytes) ||
                !engine.gpu_readable(dependency.address, dependency.bytes))
                throw gpu::Error{"unowned_draw_input", 0, dependency.address, dependency.bytes,
                                 "resource"};
            continue;
        }
        if (!std::ranges::none_of(pending, [&](const auto& item) {
                return item.address == dependency.address && item.bytes == dependency.bytes;
            }))
            continue;
        if (!direct.gpu_contains(dependency.address, dependency.bytes) ||
            !engine.gpu_readable(dependency.address, dependency.bytes))
            throw gpu::Error{"unowned_draw_input", 0, dependency.address, dependency.bytes,
                             "resource"};
        pending.push_back({dependency.address, dependency.bytes});
        staged_bytes += dependency.bytes;
    }
    if (capture.resources.size() + pending.size() > gpu::max_submission_resources ||
        existing_bytes > gpu::max_submission_bytes - staged_bytes)
        throw gpu::Error{"first_draw_scalar_budget", 0, 0, staged_bytes, "resource"};

    auto staged = gpu::draw_detail::stage_draw_inputs(
        capture, scalar_plan, fill_writes,
        [&](gpu::Address address, std::size_t bytes) -> std::optional<gpu::Resource> {
            gpu::Resource resource{address, std::vector<uint8_t>(bytes)};
            if (engine.memory().read(address, resource.bytes) != cpu::CopyResult::ok)
                throw gpu::Error{"unreadable_draw_input", 0, address, bytes, "resource"};
            return resource;
        },
        [&](const gpu::BufferExtent& output, std::size_t offset) {
            validate_dynamic_fill_output(direct, engine, authority.bottom, authority.top,
                                         output, offset);
        });
    for (const auto& dependency : plan.dependencies) {
        if (!scalar_kind(dependency.kind)) continue;
        if (!dependency.captured) continue;
        const auto expected = gpu::resource_range(dependency.address, dependency.bytes, snapshots);
        std::vector<uint8_t> live(dependency.bytes);
        if (engine.memory().read(dependency.address, live) != cpu::CopyResult::ok ||
            !std::ranges::equal(expected, live))
            throw gpu::Error{"stale_draw_input", 0, dependency.address, dependency.bytes,
                             "resource"};
    }
    try {
        capture_phase_prefix(engine, direct, staged, plan, protected_ranges, fill_writes);
    } catch (const gpu::Error& error) {
        prefix_failure = ScalarCaptureFailure{error.reason, error.address, error.bytes};
    } catch (...) {
        prefix_failure = ScalarCaptureFailure{"fragment_phase_prefix_capture_failed", 0, 0};
    }
    return staged;
}
}

inline FirstDrawCaptureResult capture_agc_first_draw_inputs(
        cpu::Engine& engine, const services::DirectMemory& direct,
        const gpu::SubmissionCapture& capture, uint64_t dcb_top,
        const DynamicAgcState& state, const DynamicVertexAuthority& authority,
        bool full_fragment_phase_view = false,
        gpu::WindowOffset initial_window_offset = gpu::WindowOffset::unknown,
        bool reuse_shader_proof = false,
        std::optional<gpu::FrameCommands>* paused_frame = nullptr,
        std::span<const gpu::CapturedLinearImage> captured_linear = {}) {
    try {
        FirstDrawCaptureResult result{};
        result.capture = first_draw_capture_detail::capture_impl(
            engine, direct, capture, dcb_top, state, authority, result.prefix_failure,
            full_fragment_phase_view, initial_window_offset, reuse_shader_proof, paused_frame, captured_linear);
        return result;
    } catch (const gpu::Error& error) {
        return {capture, ScalarCaptureFailure{error.reason, error.address, error.bytes}};
    } catch (...) {
        return {capture, ScalarCaptureFailure{"first_draw_scalar_capture_failed", 0, 0}};
    }
}
}
