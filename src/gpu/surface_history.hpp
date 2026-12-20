#pragma once
#include "gpu/fill_dispatch.hpp"
#include "gpu/tiled.hpp"

namespace ps5::gpu {
enum class SurfaceWriter { clear, draw, initial };

struct SurfaceState {
    Address address;
    uint64_t version; // one-based, local to this allocation and submission
    SurfaceWriter writer;
    std::size_t offset; // writer's packet in the submission
    bool operator==(const SurfaceState&) const = default;
};

// Value snapshots stay valid across overwrites and destruction of the history.
template<size_t Slots>
struct SurfaceVersions {
    const std::array<std::optional<SurfaceState>, Slots> sampled;
    const SurfaceState before, after;
};

using SurfaceDependencies = SurfaceVersions<3>;

// One ordered PS5S frame. Tracks dependencies for encoding only. Neither a
// validated acquire nor a recorded writer establishes actual GPU completion.
class SurfaceHistory {
    struct Entry {
        BufferExtent extent;
        std::array<Word,4> payload;
        SurfaceState last;
        std::optional<TiledSurface> view;
        bool acquired;
    };
    std::vector<Entry> entries;
    std::optional<std::size_t> previous;

    void ordered(std::size_t offset) const {
        if (previous && offset <= *previous) throw Error{"surface_order", offset};
    }

    Entry& lookup(TiledSurface surface, std::size_t offset, bool continue_attachment = false) {
        const auto [address, width, height, size, format] = surface;
        if (surface != color_tiles(address, width, height, format))
            throw Error{"tiled_extent", offset, address, size, "resource"};
        for (auto& entry : entries) {
            if (entry.extent.address != address) {
                if (fill_overlaps(entry.extent, address, size))
                    throw Error{"partial_surface_alias", offset, address, size, "resource"};
                continue;
            }
            if (entry.view && *entry.view != surface)
                throw Error{"incompatible_surface_view", offset, address, size, "resource"};
            // Unused compute outputs need not be images. Require the last
            // full overwrite to be a uniform clear before mapping a surface.
            if (entry.last.writer == SurfaceWriter::clear)
                surface.check_clear(entry.extent, entry.payload);
            const bool ordered_attachment = continue_attachment && entry.view == surface &&
                entry.last.writer == SurfaceWriter::draw && previous == entry.last.offset;
            if (!entry.acquired && !ordered_attachment)
                throw Error{"missing_batch_acquire", offset, address, size, "resource"};
            return entry;
        }
        throw Error{"missing_tiled_clear", offset, address, size, "resource"};
    }

public:
    void initial(TiledSurface surface) {
        if (previous || surface != color_tiles(surface.address, surface.width, surface.height, surface.format) ||
            std::ranges::any_of(entries, [&](const Entry& entry) {
                return fill_overlaps(entry.extent, surface.address, surface.size);
            }))
            throw Error{"invalid_initial_attachment", 0, surface.address, surface.size, "resource"};
        entries.push_back({{surface.address, 0, 0, surface.size}, {},
                           {surface.address, 0, SurfaceWriter::initial, 0}, surface, false});
    }

    SurfaceState clear(BufferExtent extent, std::array<Word,4> expected, std::size_t offset) try {
        ordered(offset);
        check_resource_range(extent.address, extent.size);
        for (auto& entry : entries) {
            const auto& old = entry.extent;
            if (!fill_overlaps(old, extent.address, extent.size)) continue;
            if (old.address != extent.address || old.size != extent.size)
                throw Error{"partial_fill_alias", offset, extent.address, extent.size, "resource"};
            // A complete overwrite reads no earlier version. The binding
            // remains fixed even when the payload changes.
            if (entry.view) entry.view->check_clear(extent, expected);
            entry.extent = extent;
            entry.payload = expected;
            entry.last = {extent.address, entry.last.version + 1, SurfaceWriter::clear, offset};
            entry.acquired = false;
            previous = offset;
            return entry.last;
        }
        if (entries.size() >= max_fill_steps) throw Error{"fill_batch_limit", offset};
        entries.push_back({extent, expected, {extent.address, 1, SurfaceWriter::clear, offset}, {}, false});
        previous = offset;
        return entries.back().last;
    } catch (Error& e) {
        e.offset = offset;
        throw;
    }

    // The reducer has already verified the scratch sequence and masks.
    // One acquire must cover the entire padded allocation of a writer.
    void acquire(const SyncEvent& event) try {
        ordered(event.offset);
        if (event.kind != SyncOp::acquire_global) throw Error{"unsupported_sync", event.offset};
        check_resource_range(event.address, event.bytes);
        for (auto& entry : entries) {
            const auto& range = entry.extent;
            if (range.address >= event.address &&
                range.address + range.size <= event.address + event.bytes)
                entry.acquired = true;
        }
        previous = event.offset;
    } catch (Error& e) {
        e.offset = event.offset;
        throw;
    }

    SurfaceDependencies draw(std::array<std::optional<TiledSurface>, 3> sampled,
                             TiledSurface target, std::size_t offset) {
        return draw_slots(sampled, target, offset);
    }

    template<size_t Slots>
    SurfaceVersions<Slots> draw_slots(const std::array<std::optional<TiledSurface>, Slots>& sampled,
                                     TiledSurface target, std::size_t offset, bool continue_attachment = false) try {
        ordered(offset);
        std::array<Entry*, Slots> sources{};
        std::array<std::optional<SurfaceState>, Slots> reads{};
        for (std::size_t i = 0; i < sampled.size(); ++i) {
            if (!sampled[i]) continue;
            const auto& surface = *sampled[i];
            if (surface.address == target.address)
                throw Error{"surface_feedback", offset, target.address, target.size, "resource"};
            sources[i] = &lookup(surface, offset);
            // An earlier slot may be the first use of this allocation.
            // Its geometry has not yet been committed to the history.
            for (std::size_t j = 0; j < i; ++j)
                if (sources[j] == sources[i] && sampled[j] != surface)
                    throw Error{"incompatible_surface_view", offset, surface.address, surface.size, "resource"};
            reads[i] = sources[i]->last;
        }
        auto& output = lookup(target, offset, continue_attachment);
        // Latch geometries and advance the cursor only after every read,
        // including the attachment load, has validated.
        const auto before = output.last;
        for (std::size_t i = 0; i < sources.size(); ++i)
            if (sources[i]) sources[i]->view = sampled[i];
        output.view = target;
        output.last = {target.address, before.version + 1, SurfaceWriter::draw, offset};
        output.acquired = false;
        previous = offset;
        return {reads, before, output.last};
    } catch (Error& e) {
        e.offset = offset;
        throw;
    }
};
}
