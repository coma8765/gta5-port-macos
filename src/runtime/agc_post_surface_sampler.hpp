#pragma once
#include "runtime/agc_post_pixel_sync.hpp"
#include <tuple>

namespace ps5::runtime {
// The predecessor and the new packet writer have separate cursor obligations.
class PostSurfaceSamplerSync {
    using Completion = PostPixelSurfaceSync::Completion;
    struct Sequence {
        Completion completion;
        PublishedList publication;
        const PostPixelSurfaceSyncSite* site;
        PostPixelSurfaceSync writer{};
    };
    std::optional<Sequence> ready, in_flight;

    static bool same_callers(const std::optional<PlatformCall::Callers>& a,
                             const std::optional<PlatformCall::Callers>& b) {
        if (!a || !b) return !a && !b;
        return std::tie(a->rbp, a->parent, a->resume, a->parent_resume) ==
               std::tie(b->rbp, b->parent, b->resume, b->parent_resume);
    }

public:
    bool begin(cpu::Engine& engine, std::optional<Completion>& pending,
               const PostPixelSurfaceSyncSite& site, CommandAllocation current,
               const RegisterList& active, const PublishedList& saved,
               std::stop_token cancel, bool indexed_owner_verified) {
        auto prior = std::exchange(pending, std::nullopt);
        if (ready || in_flight) {
            reset();
            return false;
        }
        constexpr auto bytes = 2 * sizeof(addressless_event_packet(16)) + sizeof(scratch_words) +
                               2 * 8 * sizeof(uint32_t);
        if (!prior || !indexed_owner_verified || cancel.stop_requested() || site.calls.empty() ||
            !site.calls.front().callers || current.end >= current.tail || current.tail - current.end <= bytes ||
            !std::ranges::all_of(site.calls, [](const PlatformCall& call) {
                return call.surface_sync && !call.sync_profile;
            }) || prior->matches(engine, current, active, saved) != true || cancel.stop_requested())
            return false;
        ready.emplace(Sequence{*prior, saved, &site});
        ready->writer.published(current, active, site.calls.front().callers->rbp);
        return true;
    }

    bool pending() const { return ready.has_value(); }
    void reset() { ready.reset(); in_flight.reset(); }

    const PlatformCall* select(const PostPixelSurfaceSyncSite& site, uint64_t trap, uint64_t ret, uint64_t sp) const {
        return ready && ready->site == &site ? ready->writer.select(site, trap, ret, sp) : nullptr;
    }

    void authorize(cpu::Engine& engine, const PostPixelSurfaceSyncSite& site, const PlatformCall& call,
                   const cpu::Registers& args, bool initialized, CommandAllocation current,
                   const RegisterList& active, const PublishedList& saved, std::stop_token cancel,
                   const char*& rejection, auto&& word, auto&& outer_matches) {
        auto prior = std::exchange(ready, std::nullopt);
        const auto reject = [&](const char* reason) {
            in_flight.reset();
            if (call.service != Service::event_write) throw std::runtime_error(reason);
            rejection = reason;
            throw std::runtime_error("invalid_event_caller");
        };
        if (!prior || in_flight || cancel.stop_requested()) reject("post_surface_sampler_unavailable");
        const auto* expected = prior->writer.select(site, call.trap_pc, call.return_pc, args.rsp);
        if (prior->site != &site || !expected || call.options != expected->options ||
            call.parent_return != expected->parent_return || call.sync_profile ||
            !same_callers(call.callers, expected->callers))
            reject("post_surface_sampler_order");
        // The writer checks the live cursor at the current packet boundary.
        if (prior->completion.matches_retained(engine, current, active, prior->publication) != true)
            reject("post_surface_sampler_predecessor");
        // Every AGC patch checks its full expected template. The writer pins
        // the resulting template at the checked release return.
        prior->writer.authorize(engine, site, call, args, initialized, current, active, saved, cancel,
                                rejection, word, outer_matches);
        in_flight = std::move(prior);
    }

    std::optional<Completion> returned(cpu::Engine& engine, const PostPixelSurfaceSyncSite& site,
                                       Service service, std::stop_token cancel = {}) {
        auto prior = std::exchange(in_flight, std::nullopt);
        if (cancel.stop_requested()) throw std::runtime_error("cancelled");
        if (!prior || prior->site != &site)
            throw std::runtime_error("invalid_post_surface_sampler_return");
        auto done = prior->writer.returned(engine, site, service);
        if (done) {
            const auto& end = done->allocation;
            if (!done->retained || !valid_command_buffer(engine, end.descriptor, end.base, end.end, false, end.tail))
                throw std::runtime_error("invalid_post_surface_sampler_final_packet");
        } else ready = std::move(prior);
        return done;
    }
};
}
