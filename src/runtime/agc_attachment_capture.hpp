#pragma once

#include "cpu/arm_capture_refresh.hpp"
#include "cpu/gpu_lease.hpp"
#include "gpu/metal/replay_writes.hpp"
#include "runtime/agc_first_draw_inputs.hpp"
#include "runtime/bounded.hpp"

#include <map>

namespace ps5::runtime {
inline std::vector<TiledAttachmentBacking> capture_tiled_attachment_loads(
        cpu::Engine& engine, const auto& direct, const gpu::SubmissionCapture& capture,
        const gpu::FrameCommands& frame, const DynamicVertexAuthority& authority) {
    using namespace gpu;
    std::map<Address, size_t> prior_outputs;
    std::vector<TiledSurface> requested;
    metal::ReplayWrites writes;
    size_t remaining = 8u * 1024 * 1024;
    const auto request = [&](const TiledSurface& target, size_t offset, bool writable) {
        if (const auto previous = prior_outputs.find(target.address); previous != prior_outputs.end()) {
            if (writable && !engine.gpu_writable(target.address, target.size))
                throw Error{"unowned_initial_attachment", offset, target.address, target.size, "resource"};
            if (previous->second != target.size)
                throw Error{"initial_attachment_extent_changed", offset, target.address, target.size, "resource"};
            return;
        }
        const auto aliases = [&](Address address, size_t size) {
            return first_draw_capture_detail::overlaps(target.address, target.size, address, size);
        };
        if (requested.size() == 8 || target.size > remaining ||
            !direct.gpu_contains(target.address, target.size) ||
            !engine.gpu_readable(target.address, target.size) ||
            (writable && !engine.gpu_writable(target.address, target.size)))
            throw Error{"unowned_initial_attachment", offset, target.address, target.size, "resource"};
        if (aliases(authority.bottom, authority.top - authority.bottom) ||
            std::ranges::any_of(capture.resources, [&](const Resource& resource) {
                return aliases(resource.address, resource.bytes.size());
            }) || std::ranges::any_of(prior_outputs, [&](const auto& output) {
                return aliases(output.first, output.second);
            }))
            throw Error{"initial_attachment_alias", offset, target.address, target.size, "resource"};
        writes.require_unchanged(target.address, target.size, offset);
        requested.push_back(target);
        prior_outputs.emplace(target.address, target.size);
        remaining -= target.size;
    };
    for (const auto& event : frame.events) {
        if (const auto* sync = std::get_if<SyncEvent>(&event)) {
            writes.observe(*sync);
            continue;
        }
        const auto& packet = std::get<CommandEvent>(event);
        if (packet.kind == CommandKind::dispatch) {
            const auto fill = FillDispatch(packet, FillBudget::ordered_frame).destination();
            prior_outputs.insert_or_assign(fill.address, fill.size);
            continue;
        }
        // The direct fragment T# can reference a texture retained across
        // submissions, even when this frame never renders into it. The
        // compiled sampler and ordered replay must confirm its use and view.
        const auto tag = packet.get(0x2c0f);
        if (tag == 0x91b00fac || tag == 0x91b0022c) {
            std::array<Word, 8> image{};
            for (Word i = 0; i < image.size(); ++i) image[i] = packet.require(0x2c0c + i);
            const auto source = tiled_image_geometry(image, TiledFormatPolicy::compiled);
            if (!prior_outputs.contains(source.address))
                request(source, packet.offset, false);
        }
        request(tiled_target(packet, TiledFormatPolicy::compiled), packet.offset, true);
    }
    std::vector<TiledAttachmentBacking> backings;
    backings.reserve(requested.size());
    for (const auto& surface : requested) {
        // A texture version is immutable. Mismatches force an owner read.
        if (auto v = cpu::gpu_version(engine); v && v->texture && v->texture->surface == surface &&
            v->texture->queue == capture.queue_id && v->sequence < capture.sequence &&
            cpu::current_gpu(engine, v->lease, false)) {
            backings.push_back({surface, {}, v->texture});
            continue;
        }
        auto& backing = backings.emplace_back(TiledAttachmentBacking{surface, PS5_CAPTURE_STORAGE(std::vector<uint8_t>(surface.size))});
        if (engine.memory().read(surface.address, backing.bytes) != cpu::CopyResult::ok)
            throw Error{"unreadable_initial_attachment", 0, surface.address, surface.size, "resource"};
    }
    return backings;
}
}
