#pragma once
#include "runtime/agc_builder.hpp"
#include "runtime/agc_patch.hpp"
#include "runtime/agc_surface_append.hpp"
#include <stop_token>
#include <utility>

namespace ps5::runtime {
class PostPixelSurfaceSync {
    static constexpr auto packet_bytes = sizeof(addressless_event_packet(16));
    static constexpr auto acquire_bytes = 8 * sizeof(uint32_t);
    static constexpr auto sequence_bytes = 2 * packet_bytes + sizeof(scratch_words) + 2 * acquire_bytes;
    using RetainedCommands = std::array<uint8_t, sizeof(scratch_words) + 2 * acquire_bytes>;

    static bool same_publication(const RegisterList& expected, const RegisterList& live) {
        return expected.packet && expected.table && expected.count && expected.count <= expected.capacity &&
               live.packet == expected.packet && live.table == expected.table && live.count == expected.count &&
               live.capacity == expected.capacity && !live.pending && !live.drawn;
    }

    struct Producer {
        CommandAllocation allocation;
        RegisterList published;
        uint64_t parent;
        size_t completed{};
        uint64_t bytes{};
        RetainedCommands retained{};
        size_t retained_size{};
    };
    std::optional<Producer> producer, in_flight;

public:
    struct Completion {
        CommandAllocation allocation;
        RegisterList published;
        uint64_t start;
        std::optional<RetainedCommands> retained;

    private:
        std::optional<bool> validate(cpu::Engine& engine, CommandAllocation current, const RegisterList& active,
                                     const PublishedList& saved, bool require_cursor) const {
            if (allocation != current || !current.generation || !same_publication(published, active) ||
                !same_publication(published, saved.list) || !saved.retained(engine) ||
                (require_cursor && !valid_command_buffer(engine, current.descriptor, current.base, current.end,
                                                         false, current.tail)))
                return false;
            if (!retained) return std::nullopt;
            std::array<uint8_t, sequence_bytes> read{};
            if (engine.memory().read(start, read) != cpu::CopyResult::ok) return std::nullopt;
            const auto prefix = std::bit_cast<std::array<uint8_t, 2 * packet_bytes>>(
                std::array{addressless_event_packet(16), addressless_event_packet(46)});
            return std::ranges::equal(prefix, std::span(read).first(prefix.size())) &&
                   std::ranges::equal(*retained, std::span(read).subspan(prefix.size()));
        }

    public:
        std::optional<bool> matches_retained(cpu::Engine& engine, CommandAllocation current,
                                             const RegisterList& active, const PublishedList& saved) const {
            return validate(engine, current, active, saved, false);
        }

        std::optional<bool> matches(cpu::Engine& engine, CommandAllocation current, const RegisterList& active,
                                    const PublishedList& saved) const {
            return validate(engine, current, active, saved, true);
        }
    };

    void published(CommandAllocation allocation, const RegisterList& list, uint64_t parent) {
        producer = Producer{allocation, list, parent};
    }

    bool pending() const { return producer.has_value(); }
    bool first() const { return producer && !producer->completed; }

    const PlatformCall* select(const PostPixelSurfaceSyncSite& site, uint64_t trap, uint64_t ret, uint64_t sp) const {
        if (!producer) return nullptr;
        const auto& calls = site.calls;
        if (producer->completed >= calls.size()) return nullptr;
        const auto& call = calls[producer->completed];
        return call.trap_pc == trap && call.return_pc == ret && call.rsp == sp ? &call : nullptr;
    }

    const PlatformCall* select(const MainCall& main, uint64_t trap, uint64_t ret, uint64_t sp) const {
        return main.post_pixel_surface_sync ? select(*main.post_pixel_surface_sync, trap, ret, sp) : nullptr;
    }

    void authorize(cpu::Engine& engine, const PostPixelSurfaceSyncSite& site, const PlatformCall& call,
                   const cpu::Registers& args, bool initialized, CommandAllocation current,
                   const RegisterList& active, const PublishedList& saved, std::stop_token cancel,
                   const char*& rejection, auto&& word) {
        authorize(engine, site, call, args, initialized, current, active, saved, cancel, rejection, word,
            [&](uint64_t parent) {
                if (!site.calls.front().callers) return false;
                const auto& frame = *site.calls.front().callers;
                return frame.rbp == parent && frame.rbp <= UINT64_MAX - 15 && frame.parent <= UINT64_MAX - 15 &&
                       site.update_frame && site.update_frame <= UINT64_MAX - 15 && site.update_return &&
                       word(frame.rbp) == frame.parent && word(frame.rbp + 8) == frame.resume &&
                       word(frame.parent) == site.update_frame && word(frame.parent + 8) == frame.parent_resume &&
                       word(site.update_frame + 8) == site.update_return;
            });
    }

    void authorize(cpu::Engine& engine, const PostPixelSurfaceSyncSite& site, const PlatformCall& call,
                   const cpu::Registers& args, bool initialized, CommandAllocation current,
                   const RegisterList& active, const PublishedList& saved, std::stop_token cancel,
                   const char*& rejection, auto&& word, auto&& outer_matches) {
        const auto prior = std::exchange(producer, std::nullopt);
        const auto reject = [&](const char* reason) {
            if (call.service != Service::event_write) throw std::runtime_error(reason);
            rejection = reason;
            throw std::runtime_error("invalid_event_caller");
        };
        if (!prior || in_flight || cancel.stop_requested()) reject("post_pixel_sync_unavailable");
        if (!initialized) reject("agc_not_initialized");
        if (prior->allocation != current || !current.generation || !same_publication(prior->published, active) ||
            !same_publication(prior->published, saved.list) || !saved.retained(engine))
            reject("post_pixel_sync_publication");
        if (!current.end || !current.tail || current.end > UINT64_MAX - sequence_bytes ||
            !valid_command_buffer(engine, current.descriptor, current.base, current.end + prior->bytes, false, current.tail))
            reject("post_pixel_sync_cursor");
        constexpr std::array kinds{16u, 46u};
        for (size_t i = 0; i < std::min(prior->completed, kinds.size()); ++i)
            if (word(current.end + i * packet_bytes) != std::bit_cast<uint64_t>(addressless_event_packet(kinds[i])))
                reject("post_pixel_sync_prefix");
        if (prior->retained_size) {
            RetainedCommands read{};
            auto bytes = std::span(read).first(prior->retained_size);
            if (engine.memory().read(current.end + 2 * packet_bytes, bytes) != cpu::CopyResult::ok ||
                !std::ranges::equal(bytes, std::span(prior->retained).first(prior->retained_size)))
                reject("post_pixel_sync_retained_commands");
        }

        if (prior->completed >= site.calls.size()) reject("post_pixel_sync_order");
        const auto& expected = site.calls[prior->completed];
        if (call.service != expected.service || call.trap_pc != expected.trap_pc ||
            call.return_pc != expected.return_pc || call.rsp != expected.rsp ||
            call.source != expected.source || call.output != expected.output || call.length != expected.length ||
            call.surface_sync != expected.surface_sync || args.rsp != expected.rsp)
            reject("post_pixel_sync_order");
        if (call.service == Service::event_write) {
            if (args.rdx) reject("post_pixel_event_key");
            if (const auto* reason = event_caller_rejection(initialized, current.descriptor, call, args, word))
                reject(reason);
        }
        if (!site.calls.front().callers) reject("missing_caller_profile");
        if (!outer_matches(prior->parent))
            reject("post_pixel_sync_update_caller");
        if (cancel.stop_requested()) reject("post_pixel_sync_unavailable");
        in_flight = *prior;
    }

    // Only the service dispatcher calls this after the checked guest RET.
    std::optional<Completion> returned(cpu::Engine& engine, const PostPixelSurfaceSyncSite& site, Service service) {
        auto prior = std::exchange(in_flight, std::nullopt);
        if (!prior || prior->completed >= site.calls.size() || site.calls[prior->completed].service != service)
            throw std::runtime_error("invalid_post_pixel_sync_return");
        const auto& returned = site.calls[prior->completed];
        size_t retained_bytes{};
        if (service == Service::scratch_patch && returned.length == uint64_t(PatchOp::release))
            retained_bytes = sizeof(scratch_words);
        else if (service == Service::acquire && returned.source)
            retained_bytes = acquire_bytes;
        if (retained_bytes) {
            if (prior->retained_size > prior->retained.size() - acquire_bytes - retained_bytes)
                throw std::runtime_error("post_pixel_sync_retained_size");
            auto bytes = std::span(prior->retained).subspan(prior->retained_size, retained_bytes);
            if (engine.memory().read(prior->allocation.end + 2 * packet_bytes + prior->retained_size, bytes)
                    != cpu::CopyResult::ok)
                throw std::runtime_error("post_pixel_sync_unreadable_commands");
            prior->retained_size += retained_bytes;
        }
        if (service == Service::event_write) prior->bytes += packet_bytes;
        else if (service == Service::scratch_copy) prior->bytes += sizeof(scratch_words);
        else if (service == Service::acquire) prior->bytes += acquire_bytes;
        if (++prior->completed == site.calls.size()) {
            if (prior->bytes != sequence_bytes) throw std::runtime_error("invalid_post_pixel_sync_size");
            Completion done{prior->allocation, prior->published, prior->allocation.end, {}};
            done.allocation.end += prior->bytes;
            // The earlier ranges keep their original snapshots. Read only the
            // just-returned global acquire, and leave the stop unchanged on failure.
            if (prior->retained_size == prior->retained.size() - acquire_bytes) {
                try {
                    if (engine.memory().read(done.allocation.end - acquire_bytes,
                            std::span(prior->retained).last(acquire_bytes)) == cpu::CopyResult::ok)
                        done.retained = prior->retained;
                } catch (...) {
                    // Completion evidence is unavailable for this observation.
                }
            }
            return done;
        }
        producer = *prior;
        return {};
    }
};
}
