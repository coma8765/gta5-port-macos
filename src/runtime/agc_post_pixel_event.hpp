#pragma once
#include "runtime/agc_builder.hpp"
#include "runtime/agc_surface_append.hpp"
#include <stop_token>
#include <utility>

namespace ps5::runtime {
class PostPixelSurfaceEvent {
    struct Producer {
        CommandAllocation allocation;
        RegisterList published;
        uint64_t parent;
    };
    std::optional<Producer> producer;

public:
    void published(CommandAllocation allocation, const RegisterList& list, uint64_t parent) {
        producer = Producer{allocation, list, parent};
    }

    const PostPixelSurfaceEventSite* select(const MainCall& main, uint64_t trap, uint64_t ret, uint64_t sp) const {
        if (!producer || !main.post_pixel_surface_event) return nullptr;
        const auto& site = *main.post_pixel_surface_event;
        const auto& call = site.call;
        return call.trap_pc == trap && call.return_pc == ret && call.rsp == sp ? &site : nullptr;
    }

    uint64_t apply(cpu::Engine& engine, const PostPixelSurfaceEventSite& site, const cpu::Registers& args,
                   bool initialized, CommandAllocation current, const RegisterList& active, const PublishedList& saved,
                   std::stop_token cancel, const char*& rejection, auto&& word) {
        const auto prior = std::exchange(producer, std::nullopt);
        const auto reject = [&](const char* reason) {
            rejection = reason;
            throw std::runtime_error("invalid_event_caller");
        };
        if (!prior || cancel.stop_requested()) reject("post_pixel_event_unavailable");
        const auto same = [&](const RegisterList& live) {
            const auto& expected = prior->published;
            return expected.packet && expected.table && expected.count && expected.count <= expected.capacity &&
                   live.packet == expected.packet && live.table == expected.table && live.count == expected.count &&
                   live.capacity == expected.capacity && !live.pending && !live.drawn;
        };
        if (prior->allocation != current || !current.generation || !same(active) || !same(saved.list) ||
            !saved.retained(engine)) reject("post_pixel_event_publication");
        if (!current.end || !current.tail ||
            !valid_command_buffer(engine, current.descriptor, current.base, current.end, false, current.tail))
            reject("post_pixel_event_cursor");

        const auto& call = site.call;
        if (call.service != Service::event_write || call.source != 16 || args.rsp != call.rsp || args.rdx)
            reject("post_pixel_event_key");
        if (const auto* reason = event_caller_rejection(initialized, current.descriptor, call, args, word))
            reject(reason);
        const auto& frame = *call.callers;
        if (frame.rbp != prior->parent || !site.update_frame || site.update_frame > UINT64_MAX - 15 ||
            !site.update_return || word(frame.parent) != site.update_frame || word(site.update_frame + 8) != site.update_return)
            reject("post_pixel_event_update_caller");
        if (cancel.stop_requested()) reject("post_pixel_event_unavailable");
        return agc_event_write(engine, args);
    }
};
}
