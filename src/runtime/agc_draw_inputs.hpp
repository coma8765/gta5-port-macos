#pragma once
#include "runtime/uma_capture.hpp"
#include "cpu/arm_capture_refresh.hpp"
#include "gpu/capture_draw_inputs.hpp"
#include "services/direct_memory.hpp"

namespace ps5::runtime {

struct DynamicVertexAuthority {
    uint64_t dcb{}, generation{}, bottom{}, top{}, up{}, down{};
};

struct PrimitiveValidationFailure {
    const char* reason;
    std::size_t draw_offset;
    gpu::Address address;
    std::size_t bytes;
};

struct GeometryCaptureResult {
    gpu::SubmissionCapture capture;
    std::optional<PrimitiveValidationFailure> primitive_failure;
};

inline void validate_dynamic_fill_output(const services::DirectMemory& direct,
                                         const cpu::Engine& engine, uint64_t dcb_bottom,
                                         uint64_t dcb_top, const gpu::BufferExtent& output,
                                         std::size_t offset) {
    if (dcb_top <= dcb_bottom || gpu::fill_overlaps(output, dcb_bottom, dcb_top - dcb_bottom))
        throw gpu::Error{"fill_output_dcb_alias", offset, output.address, output.size, "resource"};
    if (!direct.gpu_contains(output.address, output.size))
        throw gpu::Error{"unowned_fill_output", offset, output.address, output.size, "resource"};
    if (!engine.gpu_readable(output.address, output.size))
        throw gpu::Error{"fill_output_not_visible", offset, output.address, output.size, "resource"};
}
// Diagnostic capture only. The caller must hold the guest paused, with
// engine, session allocations and the preflighted DCB, tables and registered
// shader snapshots from this same boundary. Origin alone cannot prove this.
// Never call on imported PS5S data or after guest execution has resumed.
[[nodiscard]] inline gpu::SubmissionCapture capture_agc_draw_inputs_impl(
        cpu::Engine& engine, const services::DirectMemory& direct,
        const gpu::SubmissionCapture& capture, uint64_t dcb_top,
        gpu::FramePolicy policy = gpu::FramePolicy::profiled,
        const DynamicVertexAuthority* authority = nullptr, bool geometry_only = false,
        GeometryCaptureResult* geometry_result = nullptr, bool reuse_geometry_plan = false,
        std::optional<gpu::FrameCommands>* paused_frame = nullptr) {
    using namespace gpu;
    if (capture.origin != Origin::live) throw Error{"expected_live_submission", 8};

    // Use the paused session descriptor, never the submitted packet length.
    const auto bottom = capture.commands.address;
    if (dcb_top <= bottom || !direct.mapped(bottom, dcb_top - bottom))
        throw Error{"unverified_dcb", 0};

    uint64_t dcb_down = 0;
    if (policy == gpu::FramePolicy::generic) {
        if (!authority || !authority->dcb || !authority->generation || authority->bottom != bottom ||
            authority->top != dcb_top || authority->up != bottom + capture.commands.words.size() * sizeof(gpu::Word) ||
            authority->down < bottom || authority->down > dcb_top)
            throw Error{"unverified_dcb", 0};
        std::array<uint8_t, 32> descriptor_bytes{};
        if (engine.memory().read(authority->dcb, descriptor_bytes) != cpu::CopyResult::ok)
            throw Error{"unverified_dcb", 0};
        const auto descriptor = std::bit_cast<std::array<uint64_t, 4>>(descriptor_bytes);
        dcb_down = authority->down;
        if (descriptor[0] != bottom || descriptor[1] != dcb_top || descriptor[2] != authority->up ||
            descriptor[0] > descriptor[2] ||
            descriptor[2] > dcb_down || dcb_down > descriptor[1] || descriptor[3] != dcb_down ||
            !direct.gpu_contains(bottom, dcb_top - bottom) ||
            !engine.gpu_readable(bottom, dcb_top - bottom))
            throw Error{"unverified_dcb", 0};
    }

    // Resolve registered programs and exact scalar intervals before
    // authorizing any reads. This includes already captured inputs.
    std::vector<draw_detail::FillWrite> geometry_writes;
    const auto* frame = paused_frame && *paused_frame ? &**paused_frame : nullptr;
    const auto plan = reuse_geometry_plan
        ? draw_detail::plan_geometry_capture(capture, geometry_writes, true, paused_frame,
                                             cpu::arm_native_active(engine))
        : geometry_only ? draw_detail::collect_geometry(capture)
                        : draw_detail::collect(capture, [](const CommandEvent&) {}, policy, frame);
    for (std::size_t i = 0; i < plan.ranges.size(); ++i) {
        const auto& [address, size, captured] = plan.ranges[i];
        // The DCB includes its inactive gap and every tail slot. An
        // existing register snapshot cannot double as scalar provenance.
        if (address < dcb_top && (address >= bottom || bottom - address < size))
            throw Error{"draw_input_dcb_alias", i, address, size, "resource"};
        // Only complete planned DWORD, DWORDX2 and color DWORDX4 loads.
        // The phase and color may share a descriptor but are separate reads.
        if ((size != 4 && size != 8 && size != 16) || !direct.gpu_contains(address, size))
            throw Error{"unowned_draw_input", i, address, size, "resource"};
        if (!engine.gpu_readable(address, size))
            throw Error{"draw_input_not_visible", i, address, size, "resource"};
    }

    // The generic staging path checks the entire layout, aliases, writes
    // and budgets before invoking the provider for any missing interval.
    auto read = [&](Address address, std::size_t size) {
        const auto it = std::ranges::find(plan.ranges, address, &DrawRange::address);
        if (it == plan.ranges.end() || it->size != size)
            throw Error{"unexpected_draw_input", 0, address, size, "resource"};
        const std::size_t index = it - plan.ranges.begin();
        Resource result{address, PS5_CAPTURE_STORAGE(std::vector<uint8_t>(size))};
        if (engine.memory().read(address, result.bytes) != cpu::CopyResult::ok)
            throw Error{"unreadable_draw_input", index, address, size, "resource"};
        uma::read(direct, capture, "scalar", address, result.bytes);
        return result;
    };
    auto validate_write = [&](const gpu::BufferExtent& output, std::size_t offset) {
        validate_dynamic_fill_output(direct, engine, bottom, dcb_top, output, offset);
    };
    // The paused full-frame plan already proved every draw binding and
    // resolved the scalar intervals. Validate the fill dispatches against
    // this same snapshot, then stage using those exact plans once.
    const bool reuse_full_plan = !geometry_only && policy == FramePolicy::generic && frame;
    if (reuse_full_plan) {
        for (const auto& event : frame->events) {
            const auto* command = std::get_if<CommandEvent>(&event);
            if (command && command->kind == CommandKind::dispatch)
                draw_detail::append_fill_write(capture, *command, geometry_writes);
        }
    }
    auto staged = reuse_geometry_plan
        ? draw_detail::stage_draw_inputs(capture, plan, geometry_writes, read, validate_write)
        : reuse_full_plan ? draw_detail::stage_draw_inputs(capture, plan, geometry_writes, read)
        : geometry_only ? capture_geometry_inputs(capture, read, validate_write)
                        : capture_draw_inputs(capture, read, policy, frame);

    if (policy == gpu::FramePolicy::generic) {
        if (!reuse_geometry_plan && !reuse_full_plan)
            geometry_writes = gpu::draw_detail::collect_geometry_fill_writes(
                capture, paused_frame != nullptr, paused_frame, cpu::arm_native_active(engine));
        auto check_fill_alias = [&](gpu::Address address, std::size_t bytes) {
            const gpu::BufferExtent input{address, 1, 1, bytes};
            for (const auto& write : geometry_writes)
                if (gpu::fill_overlaps(write.extent, input.address, input.size))
                    throw Error{"fill_resource_alias", write.offset, address, bytes, "resource"};
        };
        struct VertexRead {
            gpu::Address address;
            std::size_t bytes;
            std::vector<uint8_t> data;
            bool existing{};
        };
        std::vector<VertexRead> descriptor_reads;
        std::vector<VertexRead> vertex_reads;
        std::vector<gpu::Snapshot> staged_snapshots;
        staged_snapshots.reserve(staged.resources.size());
        for (const auto& resource : staged.resources)
            staged_snapshots.push_back({resource.address, resource.bytes});
        for (const auto& draw : plan.draws) {
            if (!draw.vertex) continue;
            const auto descriptor_address = draw.vertex->descriptor;
            const bool in_tail = descriptor_address >= dcb_down &&
                descriptor_address <= dcb_top - sizeof(std::array<gpu::Word, 8>);
            const bool overlaps_dcb = descriptor_address < dcb_top &&
                bottom < descriptor_address + sizeof(std::array<gpu::Word, 8>);
            check_fill_alias(descriptor_address, 32);
            if ((overlaps_dcb && !in_tail) || (!overlaps_dcb && !direct.gpu_contains(descriptor_address, 32)) ||
                !engine.gpu_readable(descriptor_address, 32))
                throw Error{"unowned_vertex_descriptors", draw.offset, descriptor_address, 32, "resource"};
            std::array<gpu::Word, 8> words{};
            if (engine.memory().read(descriptor_address,
                    {reinterpret_cast<uint8_t*>(words.data()), sizeof(words)}) != cpu::CopyResult::ok)
                throw Error{"unreadable_vertex_descriptors", draw.offset, descriptor_address, 32, "resource"};
            uma::read(direct, capture, "vertex_descriptor", descriptor_address,
                      {reinterpret_cast<const uint8_t*>(words.data()), sizeof(words)});
            const auto range = gpu::plan_vertex_range(words, draw.vertex->count, draw.vertex->first,
                                                      gpu::FramePolicy::generic, descriptor_address);
            check_fill_alias(range.selected_address, range.selected_bytes);
            if (!direct.gpu_contains(range.selected_address, range.selected_bytes) ||
                !engine.gpu_readable(range.selected_address, range.selected_bytes) ||
                (range.selected_address < dcb_top && bottom < range.selected_address + range.selected_bytes))
                throw Error{"unowned_vertex_data", draw.offset, range.selected_address,
                            range.selected_bytes, "resource"};
            const auto prior_descriptor = std::ranges::find(descriptor_reads, descriptor_address,
                                                            &VertexRead::address);
            if (!paused_frame || prior_descriptor == descriptor_reads.end()) {
                const auto* data = reinterpret_cast<const uint8_t*>(words.data());
                const auto descriptor_data = std::span(data, sizeof(words));
                const auto existing = gpu::find_resource_range(descriptor_address, sizeof(words),
                                                               staged_snapshots);
                const bool descriptor_existing = std::ranges::equal(existing, descriptor_data);
                if (!descriptor_existing && prior_descriptor == descriptor_reads.end())
                    descriptor_reads.push_back({descriptor_address, sizeof(words),
                                                {descriptor_data.begin(), descriptor_data.end()}, false});
            }
            const bool known_vertex = std::ranges::any_of(vertex_reads, [&](const auto& prior) {
                return prior.address == range.selected_address && prior.bytes == range.selected_bytes;
            });
            if (paused_frame && known_vertex) continue;
            const bool vertex_existing = !gpu::find_resource_range(
                range.selected_address, range.selected_bytes, staged_snapshots).empty();
            if (!known_vertex)
                vertex_reads.push_back({range.selected_address, range.selected_bytes, {}, vertex_existing});
        }
        std::vector<gpu::BufferRange> layout;
        layout.reserve(staged.resources.size() + descriptor_reads.size() + vertex_reads.size());
        for (const auto& resource : staged.resources)
            layout.push_back({resource.address, resource.bytes.size()});
        for (const auto& read_range : descriptor_reads)
            if (!read_range.existing) layout.push_back({read_range.address, read_range.bytes});
        for (const auto& read_range : vertex_reads)
            if (!read_range.existing) layout.push_back({read_range.address, read_range.bytes});
        const auto new_resources = std::ranges::count_if(descriptor_reads, [](const auto& item) {
            return !item.existing;
        }) + std::ranges::count_if(vertex_reads, [](const auto& item) {
            return !item.existing;
        });
        if (staged.resources.size() + new_resources > gpu::max_submission_resources)
            throw Error{"draw_resource_limit", 0};
        std::size_t total_bytes = staged.commands.words.size() * sizeof(gpu::Word);
        for (const auto& resource : staged.resources) {
            if (resource.bytes.size() > gpu::max_submission_bytes -
                (total_bytes <= gpu::max_submission_bytes ? total_bytes : gpu::max_submission_bytes))
                throw Error{"draw_resource_limit", 0};
            total_bytes += resource.bytes.size();
        }
        for (const auto& read_range : descriptor_reads)
            if (!read_range.existing) {
                if (read_range.bytes > gpu::max_submission_bytes - total_bytes)
                    throw Error{"draw_resource_limit", 0};
                total_bytes += read_range.bytes;
            }
        for (const auto& read_range : vertex_reads)
            if (!read_range.existing) {
                if (read_range.bytes > gpu::max_submission_bytes - total_bytes)
                    throw Error{"draw_resource_limit", 0};
                total_bytes += read_range.bytes;
            }
        gpu::validate_ranges({staged.commands.address, staged.commands.words.size() * sizeof(gpu::Word)},
                             {}, {}, layout);
        for (auto& read_range : vertex_reads) {
            PS5_CAPTURE_STORAGE(read_range.data.resize(read_range.bytes));
            if (engine.memory().read(read_range.address, read_range.data) != cpu::CopyResult::ok)
                throw Error{"unreadable_vertex_data", 0, read_range.address,
                            read_range.bytes, "resource"};
            uma::read(direct, capture, "vertex", read_range.address, read_range.data);
            if (read_range.existing) {
                const auto existing = gpu::resource_range(read_range.address, read_range.bytes, staged_snapshots);
                if (!std::ranges::equal(existing, read_range.data))
                    throw Error{"stale_vertex_input", 0, read_range.address,
                                read_range.bytes, "resource"};
            }
        }
        for (auto& read_range : descriptor_reads) {
            if (read_range.existing) continue;
            gpu::Resource resource{read_range.address, std::move(read_range.data)};
            staged.resources.push_back(std::move(resource));
        }
        for (auto& read_range : vertex_reads) {
            if (read_range.existing) continue;
            gpu::Resource resource{read_range.address, std::move(read_range.data)};
            staged.resources.push_back(std::move(resource));
        }
        std::vector<gpu::Snapshot> primitive_snapshots;
        primitive_snapshots.reserve(staged.resources.size());
        for (const auto& resource : staged.resources)
            primitive_snapshots.push_back({resource.address, resource.bytes});
        std::optional<gpu::FrameCommands> primitive_frame;
        if (!paused_frame)
            primitive_frame = gpu::CommandReducer{}.reduce_frame(
                {staged.commands.words, primitive_snapshots}, staged.commands.address, gpu::FramePolicy::generic);
        const auto& events = paused_frame ? (*paused_frame)->events : primitive_frame->events;
        for (const auto& event : events) {
            const auto* draw = std::get_if<gpu::CommandEvent>(&event);
            if (!draw || draw->kind != gpu::CommandKind::draw) continue;
            const gpu::PrimitiveViews views(*draw, primitive_snapshots, gpu::FramePolicy::generic);
            views.checked_vertices();
            auto report = [&](const gpu::Error& error) {
                if (!geometry_result ||
                    (std::string_view(error.reason) != "invalid_primitive_viewport" &&
                     std::string_view(error.reason) != "invalid_primitive_dimensions"))
                    throw error;
                if (!geometry_result->primitive_failure)
                    geometry_result->primitive_failure = PrimitiveValidationFailure{
                        error.reason, draw->offset, error.address, error.bytes};
            };
            try { views.viewport(); }
            catch (const gpu::Error& error) { report(error); }
            try { views.dimensions(); }
            catch (const gpu::Error& error) { report(error); }
        }
    }

    // Existing bytes may be a subrange of a larger snapshot. Compare
    // exactly the active load and discard all staged data on mismatch.
    std::vector<Snapshot> snapshots;
    for (const auto& r : capture.resources) snapshots.push_back({r.address, r.bytes});
    for (std::size_t i = 0; i < plan.ranges.size(); ++i) {
        const auto& [address, size, captured] = plan.ranges[i];
        if (!captured) continue;
        const auto expected = resource_range(address, size, snapshots);
        if (!std::ranges::equal(expected, read(address, size).bytes))
            throw Error{"stale_draw_input", i, address, size, "resource"};
    }
    return staged;
}

[[nodiscard]] inline gpu::SubmissionCapture capture_agc_draw_inputs(
        cpu::Engine& engine, const services::DirectMemory& direct,
        const gpu::SubmissionCapture& capture, uint64_t dcb_top,
        gpu::FramePolicy policy = gpu::FramePolicy::profiled,
        const DynamicVertexAuthority* authority = nullptr,
        std::optional<gpu::FrameCommands>* paused_frame = nullptr) {
    return capture_agc_draw_inputs_impl(engine, direct, capture, dcb_top, policy, authority, false,
                                        nullptr, false, paused_frame);
}

[[nodiscard]] inline GeometryCaptureResult capture_agc_geometry_inputs(
        cpu::Engine& engine, const services::DirectMemory& direct,
        const gpu::SubmissionCapture& capture, uint64_t dcb_top,
        const DynamicVertexAuthority& authority, bool reuse_geometry_plan = false,
        std::optional<gpu::FrameCommands>* paused_frame = nullptr) {
    GeometryCaptureResult result{};
    result.capture = capture_agc_draw_inputs_impl(engine, direct, capture, dcb_top,
                                                  gpu::FramePolicy::generic, &authority, true,
                                                  &result, reuse_geometry_plan, paused_frame);
    return result;
}
}
