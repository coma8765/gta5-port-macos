#include "gpu/metal/ordered_frame.hpp"

#include <string_view>

namespace ps5::gpu::metal {

OrderedFrameReplay::OrderedFrameReplay(const SubmissionCapture& capture, ReplayRegistration registration,
                                       const SampleResolver& sampled_at, size_t diagnostic_prefix,
                                       std::span<const TiledSurface> initial, const AdmittedFrame* admitted)
    : OrderedFrameReplay(capture, registration, sampled_at, diagnostic_prefix, initial, {},
                         admitted ? &admitted->for_capture(capture) : nullptr) {}

OrderedFrameReplay::OrderedFrameReplay(const SubmissionCapture& capture, ReplayRegistration registration,
                                       const SampleResolver& sampled_at, size_t diagnostic_prefix,
                                       std::span<const TiledSurface> initial, FrameCommands owned,
                                       const FrameCommands* admitted)
    : OrderedSubmissionReplay(FillBatch(capture, FillScope::ordered_frame, FramePolicy::generic, &owned, admitted)) {
    const auto& frame = admitted ? *admitted : owned;
    reset_state = frame.reset_state;
    flip = frame.flip;
    if (!frame.matches_flip_registration(registration.handle, registration.slot))
        throw Error{"ordered_flip_registration_mismatch", flip.offset, 0, 0, "packet"};
    flip_target = rgba_tiles(registration.address, registration.width, registration.height);
    if (registration.row_bytes != flip_target.width * 4)
        throw Error{"ordered_flip_pitch_unsupported", flip.offset, 0, 0, "packet"};

    plan_operations(capture, frame.events, sampled_at, initial, diagnostic_prefix);
    if (diagnostic_prefix) return;
    if (draws.empty()) throw Error{"missing_draw", capture.commands.words.size()};
    const auto found = textures.find(flip_target.address);
    const auto writer = final_writers.find(flip_target.address);
    if (found == textures.end() || found->second != flip_target || writer == final_writers.end() ||
        writer->second.writer != SurfaceWriter::draw)
        throw Error{"ordered_flip_target_not_rendered", flip.offset, 0, 0, "packet"};
    flip_writer = writer->second;
    writes.require_unchanged(flip_target.address, flip_target.size, capture.commands.words.size(),
                             flip_writer.offset);
    complete = true;
}

OrderedSubmissionReplay::OrderedSubmissionReplay(const SubmissionCapture& capture,
        const SampleResolver& sampled_at, std::span<const TiledSurface> initial)
    : OrderedSubmissionReplay(capture, sampled_at, initial, {}) {}

OrderedSubmissionReplay::OrderedSubmissionReplay(const SubmissionCapture& capture,
        const SampleResolver& sampled_at, std::span<const TiledSurface> initial,
        std::vector<OrderedEvent> events)
    : fills(capture, FillScope::ordered_frame, FramePolicy::generic, nullptr, nullptr, &events) {
    plan_operations(capture, events, sampled_at, initial, 0);
    if (draws.empty() && !fills.dispatches()) throw Error{"missing_operation", capture.commands.words.size()};
    // Without a display target every produced surface can survive for a
    // later submission. Reject unmodeled writes after each last producer.
    for (const auto& [address, surface] : textures) {
        const auto writer = final_writers.find(address);
        if (writer != final_writers.end())
            writes.require_unchanged(address, surface.size, capture.commands.words.size(), writer->second.offset);
    }
    for (size_t i = 0; i < fills.destinations(); ++i) {
        const auto extent = fills.extent(i);
        if (!textures.contains(extent.address))
            writes.require_unchanged(extent.address, extent.size, capture.commands.words.size(),
                                     final_writers.at(extent.address).offset);
    }
    complete = true;
}

void OrderedSubmissionReplay::plan_operations(const SubmissionCapture& capture,
        std::span<const OrderedEvent> events, const SampleResolver& sampled_at,
        std::span<const TiledSurface> initial, size_t diagnostic_prefix) {
    std::vector<Snapshot> memory;
    for (const auto& resource : capture.resources) memory.push_back({resource.address, resource.bytes});
    SurfaceHistory history;
    for (const auto& surface : initial) history.initial(surface);
    const auto write_offset = [](const SurfaceState& state) -> std::optional<size_t> {
        if (state.writer == SurfaceWriter::initial) return {};
        return state.offset;
    };
    size_t next_fill = 0;
    std::optional<size_t> checked_input_offset;
    bool acquired = false;
    std::optional<TiledSurface> preceding_attachment;
    size_t first_unreleased_draw = 0;
    const auto texture = [&](TiledSurface surface, size_t offset) {
        const auto [it, inserted] = textures.emplace(surface.address, surface);
        if (!inserted && surface != it->second)
            throw Error{"incompatible_surface_view", offset, surface.address, surface.size, "resource"};
    };
    for (const auto& event : events) {
        if (const auto* sync = std::get_if<SyncEvent>(&event)) {
            preceding_attachment.reset();
            writes.observe(*sync);
            if (sync->kind == SyncOp::write_data || sync->kind == SyncOp::release_mem ||
                sync->kind == SyncOp::standalone_release)
                memory_writes.push_back(*sync);
            if (sync->kind == SyncOp::acquire_global) {
                history.acquire(*sync);
                acquired = true;
                first_unreleased_draw = draws.size();
            }
            continue;
        }
        const auto& packet = std::get<CommandEvent>(event);
        writes.require_immutable_inputs(capture.commands.address,
                                        capture.commands.words.size() * sizeof(Word), memory, packet.offset, checked_input_offset);
        checked_input_offset = packet.offset;
        if (packet.kind == CommandKind::dispatch) {
            preceding_attachment.reset();
            if (next_fill >= fills.dispatches()) throw Error{"ordered_fill_mismatch", packet.offset};
            const auto step = fills.step(next_fill);
            if (step.offset != packet.offset || step.prior_draws != draws.size())
                throw Error{"ordered_fill_mismatch", packet.offset};
            const auto overlaps = [&](const TiledSurface& surface) {
                return fill_overlaps(step.extent, surface.address, surface.size);
            };
            for (size_t i = first_unreleased_draw; i < draws.size(); ++i) {
                const auto& previous = draws[i];
                if (overlaps(previous.target) || std::ranges::any_of(previous.sampled, [&](const auto& sample) {
                        return sample && overlaps(*sample);
                    }))
                    throw Error{"missing_batch_release", packet.offset, step.extent.address, step.extent.size, "resource"};
            }
            if (groups.empty() || groups.back().prior_draws != draws.size())
                groups.push_back({next_fill, 0, draws.size(), {}});
            auto& group = groups.back();
            ++group.count;
            group.last_step[step.extent.address] = next_fill++;
            final_writers[step.extent.address] = history.clear(step.extent, step.expected, packet.offset);
        } else {
            if (!acquired && !preceding_attachment)
                throw Error{"missing_batch_acquire", packet.offset, 0, 0, "packet"};
            const auto target = tiled_target(packet, TiledFormatPolicy::compiled);
            // Consecutive graphics draws can load the same color attachment.
            // Metal orders the store and load in one tracked command buffer.
            // Sampled surfaces still require their own acquired writers.
            const bool continue_attachment = preceding_attachment == target;
            if (!acquired && !continue_attachment)
                throw Error{"missing_batch_acquire", packet.offset, 0, 0, "packet"};
            const auto sampled = [&] {
                try {
                    return sampled_at(packet, draws.size(), fills, writes);
                } catch (Error& error) {
                    error.draw_index = draws.size();
                    if (error.offset < packet.offset && (!error.stage || std::string_view(error.stage) == "resource") &&
                        std::string_view(error.reason) != "replay_memory_write_alias" &&
                        std::string_view(error.reason) != "unsupported_replay_memory_write")
                        error.offset = packet.offset;
                    throw;
                }
            }();
            const auto versions = history.draw_slots(sampled, target, packet.offset, continue_attachment);
            writes.require_unchanged(target.address, target.size, packet.offset, write_offset(versions.before));
            for (size_t i = 0; i < sampled.size(); ++i)
                if (sampled[i])
                    writes.require_unchanged(sampled[i]->address, sampled[i]->size,
                                             packet.offset, write_offset(*versions.sampled[i]));
            texture(target, packet.offset);
            for (const auto& sample : sampled) if (sample) texture(*sample, packet.offset);
            final_writers[target.address] = versions.after;
            draws.push_back({packet, target, sampled, versions});
            if (diagnostic_prefix && draws.size() == diagnostic_prefix) return;
            preceding_attachment = target;
        }
        acquired = false;
    }
    if (diagnostic_prefix) throw Error{"incomplete_ordered_diagnostic_prefix", capture.commands.words.size()};
    if (next_fill != fills.dispatches()) throw Error{"ordered_fill_mismatch", capture.commands.words.size()};
}
}
