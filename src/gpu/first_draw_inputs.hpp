#pragma once

#include "gpu/capture_draw_inputs.hpp"
#include "gpu/draw_surfaces.hpp"
#include "gpu/image_view.hpp"
#include "gpu/raster.hpp"
#include "gpu/surface_history.hpp"

#include <algorithm>
#include <optional>
#include <string_view>

namespace ps5::gpu {

enum class FirstDrawDependencyKind {
    target, sampled_image, selectors, viewport, dimensions, vertex_descriptor, vertex,
    fragment_parameters, fragment_phase, fragment_color, fragment_filter_step
};

enum class FirstDrawDependencyProvenance { captured_snapshot, prior_fill, unverified_external };

struct FirstDrawDependency {
    FirstDrawDependencyKind kind{};
    Address address{};
    std::size_t bytes{};
    bool captured{};
    bool produced_by_fill{};
    FirstDrawDependencyProvenance provenance{};
    std::optional<std::size_t> producer_offset;
    std::optional<uint64_t> surface_version;
    Word producer_value{};
};

struct FirstDrawInputs {
    std::size_t draw_offset{};
    fragment_resource::Profile profile{};
    std::vector<FirstDrawDependency> dependencies;
    bool viewport_valid{};
    bool dimensions_valid{};
    // Every dependency is either snapshot-captured or backed by a verified
    // prior fill/version. This is not a renderer or presentation claim.
    bool all_dependencies_captured{};
    bool surface_history_valid{};
    const char* surface_history_error{};
    std::optional<BufferRange> fragment_phase_prefix;
};

struct CapturedLinearImage {
    std::array<Word, 8> descriptor;
    BufferRange range;
};

namespace first_draw_detail {
inline bool overlaps(Address left, std::size_t left_bytes, Address right, std::size_t right_bytes) {
    return left_bytes && right_bytes && left <= UINT64_MAX - left_bytes &&
           right <= UINT64_MAX - right_bytes && left < right + right_bytes &&
           right < left + left_bytes;
}

struct FillProducer {
    BufferExtent output{};
    std::size_t offset{};
    Address program{};
    std::array<Word, 4> data{};
};

}

// Resolve only the earliest real draw. This deliberately does not decode or
// require later fragment profiles: a later unsupported draw cannot invalidate
// an independently provable first-draw dependency plan.
inline FirstDrawInputs first_draw_inputs(const SubmissionCapture& capture,
                                        bool full_fragment_phase_view = false,
                                        WindowOffset initial_window_offset = WindowOffset::unknown,
                                        const FrameCommands* paused_frame = nullptr,
                                        std::span<const CapturedLinearImage> captured_linear = {}) {
    validate_submission(capture, runtime_layout(capture.origin));

    std::vector<Snapshot> memory;
    memory.reserve(capture.resources.size());
    for (const auto& resource : capture.resources)
        memory.push_back({resource.address, resource.bytes});

    std::optional<FrameCommands> local_frame;
    if (!paused_frame)
        local_frame = CommandReducer{}.reduce_frame({capture.commands.words, memory},
                                                    capture.commands.address, FramePolicy::generic);
    const auto& frame = paused_frame ? *paused_frame : *local_frame;
    const CommandEvent* draw = nullptr;
    for (const auto& event : frame.events) {
        const auto* candidate = std::get_if<CommandEvent>(&event);
        if (candidate && candidate->kind == CommandKind::draw) {
            draw = candidate;
            break;
        }
    }
    if (!draw) throw Error{"missing_first_draw", capture.commands.words.size()};
    resolve_primitive_vertex(capture, *draw);

    FirstDrawInputs result;
    result.draw_offset = draw->offset;
    const auto add = [&](FirstDrawDependencyKind kind, Address address, std::size_t bytes,
                         bool produced_by_fill = false) {
        bool captured = false;
        try {
            (void)resource_range(address, bytes, memory);
            captured = true;
        } catch (const Error& error) {
            if (std::string_view(error.reason) != "missing_range") throw;
        }
        result.dependencies.push_back({kind, address, bytes, captured, produced_by_fill,
                                       captured ? FirstDrawDependencyProvenance::captured_snapshot
                                                 : FirstDrawDependencyProvenance::unverified_external,
                                       std::nullopt, std::nullopt, 0});
    };

    Address target_address = 0;
    std::size_t target_bytes = 0;
    try {
        const auto target = tiled_target(*draw);
        target_address = target.address;
        target_bytes = target.size;
    } catch (const Error&) {
        const auto target = resolve_target(*draw, memory);
        target_address = target.address;
        target_bytes = target.bytes.size();
    }
    add(FirstDrawDependencyKind::target, target_address, target_bytes);

    const auto fragment = resolve_draw_fragment(capture, *draw, draw->require(0xa1b6));
    result.profile = fragment.profile;

    const PrimitiveViews views(*draw, memory, FramePolicy::generic);
    views.viewport();
    result.viewport_valid = true;
    try {
        views.dimensions();
        result.dimensions_valid = true;
    } catch (const Error& error) {
        if (std::string_view(error.reason) != "invalid_primitive_dimensions") throw;
    }
    add(FirstDrawDependencyKind::selectors, views.selectors_address(), 8);
    add(FirstDrawDependencyKind::viewport, views.viewport_buffer().load_address<2>(0), 8);
    add(FirstDrawDependencyKind::dimensions, views.dimensions_buffer().load_address<2>(0), 8);
    add(FirstDrawDependencyKind::vertex_descriptor, views.vertex_descriptor_address(), 32);
    const auto vertex = views.checked_vertices();
    add(FirstDrawDependencyKind::vertex, vertex.address, vertex.stride * vertex.records);

    if (fragment_resource::uses_parameters(fragment.profile)) {
        add(FirstDrawDependencyKind::fragment_parameters,
            parameter_buffer(*draw).load_address<2>(0), 8);
        const auto phase = phase_buffer(*draw);
        const auto load = phase.load_address<1>(0x570);
        add(FirstDrawDependencyKind::fragment_phase, load, sizeof(Word));
        const auto size = full_fragment_phase_view ? phase.size_bytes()
                                                   : load - phase.address() + sizeof(Word);
        const BufferRange prefix{phase.address(), size};
        const auto write_may_alias = [&](const OrderedEvent& event) {
            const auto* sync = std::get_if<SyncEvent>(&event);
            if (!sync || sync->offset >= draw->offset) return false;
            if (sync->kind == SyncOp::standalone_release)
                return sync->address && (sync->mask >> 29) != 0;
            return (sync->kind == SyncOp::write_data || sync->kind == SyncOp::release_mem) &&
                   first_draw_detail::overlaps(prefix.address, prefix.bytes, sync->address, sync->bytes);
        };
        if (!std::ranges::any_of(frame.events, write_may_alias))
            result.fragment_phase_prefix = prefix;
    }
    if (fragment.profile == fragment_resource::Profile::color)
        add(FirstDrawDependencyKind::fragment_color,
            phase_buffer(*draw).load_address<4>(ColorProgram::color_offset), 4 * sizeof(Word));
    if (fragment_resource::is_filter(fragment.profile))
        add(FirstDrawDependencyKind::fragment_filter_step,
            phase_buffer(*draw).load_address<1>(FilterProgram::step().byte_offset), sizeof(Word));

    std::array<std::optional<BufferRange>, 3> linear_slots;
    const auto surfaces = draw_surfaces(*draw, fragment.profile, [&](Word slot, const Error& error) {
        if (std::string_view(error.reason) != "unsupported_tiled_image" || captured_linear.empty()) throw error;
        std::array<Word, 8> descriptor;
        for (Word i = 0; i < descriptor.size(); ++i) descriptor[i] = draw->require(0x2c0c + 8 * slot + i);
        const auto backing = std::ranges::find(captured_linear, descriptor, &CapturedLinearImage::descriptor);
        if (backing == captured_linear.end()) throw error;
        linear_slots[slot] = backing->range;
    });
    std::vector<first_draw_detail::FillProducer> producers;
    SurfaceHistory history;
    for (const auto& event : frame.events) {
        const auto* command = std::get_if<CommandEvent>(&event);
        if (command && command->offset < draw->offset && command->kind == CommandKind::dispatch) {
            const auto footprint = decode_fill_footprint(*command);
            bool program_present = false;
            for (const auto& resource : capture.resources)
                if (resource.address <= footprint.program &&
                    footprint.program - resource.address <= resource.bytes.size() &&
                    fill_words * sizeof(Word) <= resource.bytes.size() -
                        (footprint.program - resource.address)) {
                    program_present = true;
                    break;
                }
            if (!program_present) throw Error{"missing_fill_program", command->offset};
            const auto code = draw_detail::validated_fill_code(capture, footprint.program,
                                                                command->offset);
            const auto program = decode_fill(code);
            std::array<Word, 4> mapped{};
            for (std::size_t i = 0; i < mapped.size(); ++i)
                mapped[i] = footprint.data[program.channels()[i]];
            check_fill_input(footprint.output, capture.commands.address,
                             capture.commands.words.size() * sizeof(Word), command->offset);
            for (const auto& resource : capture.resources)
                check_fill_input(footprint.output, resource.address, resource.bytes.size(),
                                 command->offset);
            history.clear(footprint.output, mapped, command->offset);
            producers.push_back({footprint.output, command->offset, footprint.program, mapped});
            continue;
        }
        const auto* sync = std::get_if<SyncEvent>(&event);
        if (sync && sync->offset < draw->offset && sync->kind == SyncOp::acquire_global)
            history.acquire(*sync);
    }
    TiledSurface target_surface{};
    bool tiled_target_valid = false;
    try {
        target_surface = tiled_target(*draw);
        tiled_target_valid = true;
    } catch (const Error&) {
        result.surface_history_error = "unsupported_raster_target";
    }
    std::optional<SurfaceDependencies> surface_dependencies;
    if (tiled_target_valid) {
        resolve_write_mask(*draw);
        // A verified suspend supplies the window default for a bare flip.
        // When present, the guest's explicit reset state governs the default.
        const bool zero_window = frame.reset_state == 0 ||
            (frame.reset_state == no_frame_reset_packet && initial_window_offset == WindowOffset::verified_reset_zero);
        (void)resolve_raster(*draw, target_surface.width, target_surface.height,
                             zero_window ? WindowOffset::verified_reset_zero : WindowOffset::unknown,
                             FramePolicy::generic);
        try {
            surface_dependencies.emplace(history.draw(surfaces, target_surface, draw->offset));
            result.surface_history_valid = true;
        } catch (const Error& error) {
            if (std::string_view(error.reason) == "missing_batch_acquire" ||
                std::string_view(error.reason) == "missing_tiled_clear")
                result.surface_history_error = error.reason;
            else
                throw;
        }
    }
    const auto latest_producer = [&](Address address, std::size_t bytes) {
        const first_draw_detail::FillProducer* latest = nullptr;
        for (const auto& producer : producers) {
            if (!first_draw_detail::overlaps(producer.output.address, producer.output.size,
                                             address, bytes))
                continue;
            if (producer.output.address != address || producer.output.size != bytes)
                throw Error{"partial_fill_producer", producer.offset};
            if (!latest || producer.offset > latest->offset) latest = &producer;
        }
        return latest;
    };
    const auto mark_surface = [&](FirstDrawDependency& dependency,
                                  const SurfaceState* state) {
        if (!state || state->writer != SurfaceWriter::clear) return;
        const auto* producer = latest_producer(dependency.address, dependency.bytes);
        if (!producer || producer->offset != state->offset)
            throw Error{"surface_writer_mismatch", result.draw_offset};
        dependency.produced_by_fill = true;
        dependency.provenance = dependency.captured
            ? FirstDrawDependencyProvenance::captured_snapshot
            : FirstDrawDependencyProvenance::prior_fill;
        dependency.producer_offset = state->offset;
        dependency.surface_version = state->version;
        dependency.producer_value = producer->data[0];
    };
    if (surface_dependencies) {
        for (auto& dependency : result.dependencies)
            if (dependency.kind == FirstDrawDependencyKind::target)
                mark_surface(dependency, &surface_dependencies->before);
    }
    const auto surface_count = draw_surface_count(fragment.profile);
    for (std::size_t slot = 0; slot < surface_count; ++slot) {
        if (const auto& linear = linear_slots[slot]) {
            add(FirstDrawDependencyKind::sampled_image, linear->address, linear->bytes);
            continue;
        }
        const auto& surface = surfaces[slot];
        if (!surface) throw Error{"missing_sampled_image", draw->offset};
        const auto* latest = latest_producer(surface->address, surface->size);
        if (!latest) throw Error{"unexplained_sampled_image", draw->offset};
        {
            const auto& producer = *latest;
            if (!std::ranges::all_of(producer.data,
                                     [&](Word value) { return value == producer.data[0]; }))
                throw Error{"nonuniform_fill_producer", producer.offset};
        }
        add(FirstDrawDependencyKind::sampled_image, surface->address, surface->size, true);
        auto& dependency = result.dependencies.back();
        const SurfaceState* state = nullptr;
        if (surface_dependencies && surface_dependencies->sampled[slot])
            state = &*surface_dependencies->sampled[slot];
        if (state) {
            mark_surface(dependency, state);
        } else {
            dependency.produced_by_fill = true;
            dependency.provenance = dependency.captured
                ? FirstDrawDependencyProvenance::captured_snapshot
                : FirstDrawDependencyProvenance::prior_fill;
            dependency.producer_offset = latest->offset;
            dependency.producer_value = latest->data[0];
        }
    }

    const auto command_bytes = capture.commands.words.size() * sizeof(Word);
    for (std::size_t i = 0; i < result.dependencies.size(); ++i) {
        const auto& dependency = result.dependencies[i];
        if (first_draw_detail::overlaps(dependency.address, dependency.bytes,
                                        capture.commands.address, command_bytes))
            throw Error{"first_draw_input_alias", draw->offset};
        for (std::size_t j = 0; j < i; ++j) {
            const auto& prior = result.dependencies[j];
            if (first_draw_detail::overlaps(dependency.address, dependency.bytes,
                                            prior.address, prior.bytes))
                throw Error{"first_draw_input_alias", draw->offset};
        }
    }
    // First-draw replay cannot apply standalone release stores. Reject a
    // store that can change any input used by the captured draw.
    for (const auto& event : frame.events) {
        const auto* sync = std::get_if<SyncEvent>(&event);
        if (!sync || sync->kind != SyncOp::standalone_release ||
            sync->offset >= draw->offset || !sync->address)
            continue;
        const auto data_select = sync->mask >> 29;
        if (!data_select) continue;
        // The pinned PM4 implementation supports a DWORD value and
        // 64-bit values or counters, but does not implement GDS copies.
        if (data_select > 4)
            throw Error{"unsupported_first_draw_release_store", sync->offset,
                        sync->address, 0, "resource"};
        const std::size_t bytes = data_select == 1 ? sizeof(Word) : sizeof(Address);
        constexpr Address address_limit = Address{1} << 48;
        if (sync->address % bytes || sync->address >= address_limit ||
            bytes > address_limit - sync->address)
            throw Error{"invalid_first_draw_release_range", sync->offset,
                        sync->address, bytes, "resource"};
        const auto aliases = [&](Address address, std::size_t size) {
            return first_draw_detail::overlaps(address, size, sync->address, bytes);
        };
        // Register tables and shader code can also be read from the capture.
        if (aliases(capture.commands.address, command_bytes) ||
            std::ranges::any_of(capture.resources, [&](const Resource& resource) {
                return aliases(resource.address, resource.bytes.size());
            }) ||
            std::ranges::any_of(result.dependencies, [&](const FirstDrawDependency& dependency) {
                return aliases(dependency.address, dependency.bytes);
            }))
            throw Error{"first_draw_release_alias", sync->offset,
                        sync->address, bytes, "resource"};
    }
    result.all_dependencies_captured = std::ranges::all_of(result.dependencies,
        [&](const auto& dependency) {
            if (dependency.captured) return true;
            return result.surface_history_valid && dependency.produced_by_fill &&
                   dependency.provenance == FirstDrawDependencyProvenance::prior_fill &&
                   dependency.producer_offset.has_value() && dependency.surface_version.has_value();
        });
    return result;
}
}
