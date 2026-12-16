#pragma once
#include "gpu/submission.hpp"
#include "runtime/agc_draw_auto.hpp"
#include "services/direct_memory.hpp"

#include <algorithm>
#include <array>
#include <bit>

namespace ps5::runtime {
// An initial static draw, two streamed draws and three static reuses,
// then eleven stream slices followed by a return to the static geometry.
// PS5S v1 cannot describe successive versions of a reused slot. Reject the
// whole vertex stage on ambiguity, preserving earlier diagnostic stages.
class AgcVertices {
    static constexpr uint64_t capacity = 4 * 1024 * 1024;
    static constexpr uint64_t slot = capacity - 3 * 4096 - 512;
    static constexpr uint64_t stream_slot = slot - 512, stream_mapping = 38 * 65536;
    static constexpr uint64_t following_slot = stream_slot - 512;
    static constexpr uint64_t direct_slot = following_slot - 4096 - 512;
    static constexpr uint64_t nested_slot = direct_slot - 4096 - 512;
    static constexpr std::array reuse_slots{direct_slot, nested_slot, nested_slot - 512};
    struct Reuse { uint64_t packet{}, entry{}; };
    std::array<Reuse, reuse_slots.size()> reused{};
    size_t reuses{};
    static constexpr uint32_t vertex_base_offset = 0x24a;
    using Descriptors = std::array<uint8_t, 32>;
    using Records = std::array<uint8_t, 192>;
    bool seen{};
    uint64_t command{}, draw{}, vertices{};
    Descriptors descriptors{};
    Records records{};
    uint64_t stream_draw{}, stream{};
    Descriptors stream_descriptors{};
    std::array<uint8_t, 24 * 32> stream_records{};
    uint64_t following_draw{}, following_entry{};
    Descriptors following_descriptors{};
    std::array<uint8_t, 12 * 32> following_records{};

    struct StreamSlice {
        Reuse draw{};
        std::array<uint8_t, gpu::outer_stream_count * 32> records{};
    };
    std::vector<StreamSlice> slices{};
    // The first static reuse is adjacent to the last tile. The next
    // descriptor is below a newly allocated 4 KiB interpolant page.
    static constexpr auto static_slot = reuse_slots.back() - (gpu::outer_stream_limit + 1) * 512;
    static constexpr auto relocated_slot = static_slot - 4096 - 512;
    static constexpr std::array static_slots{static_slot, relocated_slot, relocated_slot - 128 - 512};
    std::array<Reuse, static_slots.size()> after_tiles{};
    PixelAllocation pixels{}, stream_pixels{};
    static constexpr auto restored_slot = static_slots.back() - 512;
    static constexpr auto restored_offset = gpu::restored_stream_first * 32;
    static constexpr auto restored_pair = (uint64_t{gpu::restored_stream_first} << 32) | vertex_base_offset;
    static_assert(gpu::restored_stream_first == 24 + 12 &&
                  gpu::restored_stream_first + gpu::restored_stream_count <= gpu::outer_first(0));
    Reuse restored{};
    std::vector<uint8_t> restored_records{};
    size_t returned{};
    static constexpr uint64_t outer_slot(size_t i) { return reuse_slots.back() - (i + 1) * 512; }
    static constexpr uint32_t first(size_t i) { return gpu::outer_first(static_cast<uint32_t>(i)); }
    static constexpr uint64_t outer_pair(size_t i) { return (uint64_t(first(i)) << 32) | vertex_base_offset; }

    static bool stream_readable(cpu::Engine& engine, const services::DirectMemory& memory,
                                uint64_t data) {
        return memory.mapped(data, stream_mapping) && engine.gpu_readable(data, stream_mapping);
    }

    static bool readable(cpu::Engine& engine, const services::DirectMemory& memory,
                         uint64_t base, uint64_t data) {
        // DirectMemory only admits disjoint, whole session allocations.
        // There is no release or remap within this session.
        return memory.mapped(base, capacity) && memory.mapped(data, 65536) &&
               engine.gpu_readable(base, capacity) && engine.gpu_readable(data, sizeof(Records));
    }

public:
    // Called after valid_vertex_config and the checked DRAW_INDEX_AUTO
    // append. Only the pinned upload site supplies the vertex allocation.
    void remember(cpu::Engine& engine, const services::DirectMemory& memory, uint64_t base,
                  uint64_t packet, uint64_t tail, uint64_t data, const Descriptors& staged) {
        command = 0;
        if (seen) return;
        seen = true;
        if (!readable(engine, memory, base, data) || tail != base + slot ||
            packet < base || packet > tail - 12 || packet % 4) return;
        // Recheck both addresses against the trusted allocation before
        // reading any records. Preserve flags and format words verbatim.
        const auto views = std::bit_cast<std::array<uint64_t, 4>>(staged);
        for (unsigned i : {0u, 2u})
            if ((views[i] & 0xffffffffffffull) != data + i * 8 ||
                ((views[i] >> 48) & 0x3fff) != 32 || uint32_t(views[i+1]) != 6) return;
        if (engine.memory().read(tail, descriptors) != cpu::CopyResult::ok || descriptors != staged ||
            engine.memory().read(data, records) != cpu::CopyResult::ok) return;
        command = base;
        draw = packet;
        vertices = data;
    }

    // valid_stream_views checks the whole mapping and the pair's capacity.
    // The following draw starts at record 24 in that same mapping. Its
    // installed slot and UC entry come from the verified callback frame.
    void remember_stream(cpu::Engine& engine, const services::DirectMemory& memory, uint64_t base,
                         uint64_t packet, uint64_t tail, uint64_t data, const Descriptors& staged,
                         DrawSource source = DrawSource::streamed, uint64_t entry = 0) {
        if (source == DrawSource::restored) {
            const bool eligible = command && command == base && returned == 3 && !restored.packet;
            command = 0;
            const auto prior = after_tiles.back();
            std::array<uint8_t, 8> pair{};
            Descriptors installed{};
            if (!eligible || tail != base + restored_slot || data != stream || staged != stream_descriptors ||
                packet < prior.packet + 12 || packet > tail - 12 || packet % 4 ||
                entry <= prior.entry || entry > base + capacity - 8192 - 8 || entry % 8 ||
                !readable(engine, memory, base, vertices) || !stream_readable(engine, memory, stream) ||
                !pixels.retained(engine) ||
                engine.memory().read(prior.entry, pair) != cpu::CopyResult::ok ||
                std::bit_cast<uint64_t>(pair) != vertex_base_offset ||
                engine.memory().read(base + static_slots.back(), installed) != cpu::CopyResult::ok ||
                installed != descriptors ||
                engine.memory().read(entry, pair) != cpu::CopyResult::ok ||
                std::bit_cast<uint64_t>(pair) != restored_pair ||
                engine.memory().read(tail, installed) != cpu::CopyResult::ok || installed != staged) return;
            restored_records.resize(gpu::restored_stream_count * 32);
            if (engine.memory().read(stream + restored_offset, restored_records) != cpu::CopyResult::ok) return;
            restored = {packet, entry};
            command = base;
            return;
        }
        if (source == DrawSource::outer) {
            const auto slice_count = slices.size();
            const bool eligible = command && command == base && slice_count < gpu::outer_stream_limit && reuses == reused.size();
            command = 0;
            std::array<uint8_t, 8> pair{};
            Descriptors installed{};
            if (!eligible) return;
            const auto previous = slice_count ? slices[slice_count - 1].draw : reused.back();
            auto& slice = slices.emplace_back();
            if (tail != base + outer_slot(slice_count) || data != stream || staged != stream_descriptors ||
                packet < previous.packet + 12 || packet > tail - 12 || packet % 4 ||
                entry <= previous.entry || entry > base + capacity - 8192 - 8 || entry % 8 ||
                !readable(engine, memory, base, vertices) || !stream_readable(engine, memory, stream) ||
                engine.memory().read(entry, pair) != cpu::CopyResult::ok || std::bit_cast<uint64_t>(pair) != outer_pair(slice_count) ||
                engine.memory().read(tail, installed) != cpu::CopyResult::ok || installed != staged ||
                engine.memory().read(stream + first(slice_count) * 32, slice.records) != cpu::CopyResult::ok) return;
            slice.draw = {packet, entry};
            command = base;
            return;
        }
        const bool eligible = command && command == base && !following_draw;
        seen = true;
        command = 0; // Never fall back to a prefix on a failed publication.
        const bool following = source == DrawSource::following;
        if (!eligible || (!following && source != DrawSource::streamed) ||
            following != bool(stream_draw) || (following && data != stream) ||
            tail != base + (following ? following_slot : stream_slot) ||
            packet < (following ? stream_draw : draw) + 12 || packet > tail - 12 ||
            packet % 4 || !readable(engine, memory, base, vertices) ||
            !stream_readable(engine, memory, data)) return;
        const auto views = std::bit_cast<std::array<uint64_t, 4>>(staged);
        for (unsigned i : {0u, 2u})
            if (views[i] != ((32ull << 48) | (data + i * 8)) || uint32_t(views[i+1]) != 76800)
                return;

        auto& installed = following ? following_descriptors : stream_descriptors;
        if (engine.memory().read(tail, installed) != cpu::CopyResult::ok || installed != staged) return;
        if (following) {
            // Only a write to UC 0xc24a in the last pair of the restarted
            // table authorizes fetching the stream at record 24.
            constexpr auto uc = capacity - 3 * 4096;
            std::array<uint8_t, 8> bytes{};
            if (entry < base + uc || entry > base + uc + 4088 || entry % 8 ||
                engine.memory().read(entry, bytes) != cpu::CopyResult::ok) return;
            const auto pair = std::bit_cast<std::array<uint32_t, 2>>(bytes);
            if (pair[0] != vertex_base_offset || pair[1] != 24 ||
                engine.memory().read(stream + stream_records.size(), following_records) != cpu::CopyResult::ok)
                return;
            following_entry = entry;
            following_draw = packet;
        } else {
            if (engine.memory().read(data, stream_records) != cpu::CopyResult::ok) return;
            stream_draw = packet;
            stream = data;
        }
        command = base;
    }

    // The direct update binds the initial six records through a new slot.
    // Reusing a snapshot is safe only while both versions are identical.
    void remember_direct(cpu::Engine& engine, const services::DirectMemory& memory, uint64_t base,
                         uint64_t packet, uint64_t tail, uint64_t data, const Descriptors& staged,
                         uint64_t entry) {
        // Returning to the static data requires a fresh descriptor after
        // the complete tile sequence, never midway through a stream.
        const bool tiled = slices.size() == gpu::outer_stream_limit;
        const bool eligible = command && command == base && following_draw &&
            (tiled ? returned < after_tiles.size() : slices.empty() && reuses < reused.size());
        seen = true;
        command = 0;
        constexpr auto uc = capacity - 3 * 4096;
        std::array<uint8_t, 8> pair{};
        Records live{};
        Descriptors installed{};
        if (!eligible) return;
        const auto previous = returned ? after_tiles[returned - 1] : tiled ? slices.back().draw :
                              reuses ? reused[reuses - 1] : Reuse{following_draw, following_entry};
        const auto expected_slot = tiled ? static_slots[returned] : reuse_slots[reuses];
        if (tail != base + expected_slot || data != vertices || staged != descriptors ||
            packet < previous.packet + 12 || packet > tail - 12 || packet % 4 ||
            entry <= previous.entry || entry > base + uc + 4088 || entry % 8 ||
            !readable(engine, memory, base, data) ||
            engine.memory().read(entry, pair) != cpu::CopyResult::ok ||
            std::bit_cast<uint64_t>(pair) != vertex_base_offset ||
            engine.memory().read(tail, installed) != cpu::CopyResult::ok || installed != descriptors ||
            engine.memory().read(data, live) != cpu::CopyResult::ok || live != records) return;
        // Validate the clone source at the draw too. A later restoration
        // before submission cannot make a changed source unambiguous.
        if (returned && (engine.memory().read(base + static_slots[returned - 1], installed) != cpu::CopyResult::ok ||
                         installed != descriptors || engine.memory().read(previous.entry, pair) != cpu::CopyResult::ok ||
                         std::bit_cast<uint64_t>(pair) != vertex_base_offset)) return;
        if (tiled) after_tiles[returned++] = {packet, entry};
        else reused[reuses++] = {packet, entry};
        command = base;
    }

    // Only the input draw owns the allocation between the final two slots.
    // Preserve the original pin rather than sampling a new version here.
    void remember_pixels(cpu::Engine& engine, const PixelAllocation& allocation) {
        const auto start = allocation.packet.source;
        const auto end = after_tiles[2].packet;
        const auto words = std::bit_cast<std::array<uint64_t, 16>>(allocation.packet.bytes);
        if (!command || returned != 3 || pixels.packet.source ||
            words.back() != allocation.block.source ||
            allocation.block.source != command + relocated_slot - allocation.block.bytes.size() ||
            start < after_tiles[1].packet + 12 || start > end || end - start < allocation.packet.bytes.size() ||
            !allocation.retained(engine)) {
            command = 0;
            return;
        }
        pixels = allocation;
    }

    // The stream can bind another input block after the draw. Keep both
    // allocations because the older packet still names the earlier block.
    bool pin_stream_pixels(cpu::Engine& engine, uint64_t dcb, uint64_t start, uint64_t end, uint64_t tail) {
        return command && restored.packet && start >= restored.packet + 12 &&
               tail == command + restored_slot && pixels.retained(engine) &&
               stream_pixels.pin(engine, dcb, command, start, end, tail);
    }

    bool pixels_retained(cpu::Engine& engine) const {
        return (!pixels.packet.source || pixels.retained(engine)) &&
               (!stream_pixels.packet.source || stream_pixels.retained(engine));
    }

    // Called on the paused submission. A later downward allocation may
    // extend below our slot, but the live slot and data must still match.
    bool append(cpu::Engine& engine, const services::DirectMemory& memory,
                gpu::SubmissionCapture& capture, uint64_t down, uint64_t top) const try {
        const auto& words = capture.commands.words;
        const auto slice_count = slices.size();
        const auto first_slice = 3 + reuses;
        const auto past_slices = first_slice + slice_count;
        const size_t draws = following_draw ? past_slices + returned + bool(restored.packet) : stream_draw ? 2 : 1;
        const bool inputs = returned == 3;
        const bool rebound = stream_pixels.packet.source != 0;
        const auto lowest = rebound ? restored_slot - stream_pixels.block.bytes.size() :
                            restored.packet ? restored_slot : returned ? static_slots[returned - 1] :
                            slice_count ? outer_slot(slice_count - 1) : reuses ? reuse_slots[reuses - 1] :
                            following_draw ? following_slot : stream_draw ? stream_slot : slot;
        if (!command || capture.origin != gpu::Origin::live || capture.commands.address != command ||
            top != command + capacity || down < command ||
            down > command + lowest || down % 4 ||
            words.size() > (down - command) / 4 ||
            capture.resources.size() > gpu::max_submission_resources - (draws * 2 - reuses - returned + inputs + rebound) ||
            (inputs && !pixels.packet.source) || !pixels_retained(engine) ||
            (stream_draw && !stream_readable(engine, memory, stream)) ||
            !readable(engine, memory, command, vertices)) return false;
        gpu::validate_submission(capture);

        std::vector<gpu::Snapshot> snapshots;
        std::vector<gpu::BufferRange> ranges;
        for (const auto& r : capture.resources) {
            snapshots.push_back({r.address, r.bytes});
            ranges.push_back({r.address, r.bytes.size()});
        }
        const Reuse initial[]{{draw, 0}, {stream_draw, 0}, {following_draw, following_entry}};
        constexpr uint32_t counts[]{6, 24, 12};
        size_t found = 0;
        bool matched_base = false;
        unsigned matched_pixels = 0;
        uint32_t first_vertex = 0;
        for (const auto& p : gpu::inspect({words, snapshots})) {
            for (const auto* allocation : {&pixels, &stream_pixels}) {
                if (command + p.offset * 4 != allocation->packet.source) continue;
                const auto pinned = std::bit_cast<std::array<uint32_t, 32>>(allocation->packet.bytes);
                if (p.payload.size() != pinned.size() - 1 || pinned[0] != 0xc01e7600 || pinned[1] != 12 ||
                    !std::equal(pinned.begin(), pinned.end(), words.begin() + p.offset)) return false;
                ++matched_pixels;
            }
            // Use the same last UC write as replay. The first two snapshots
            // start at record zero even when a later draw uses the same stream.
            if (p.opcode == 0x64) {
                for (size_t i = 0; i < p.pairs.size(); i += 2)
                    if (p.pairs[i] == vertex_base_offset) first_vertex = p.pairs[i + 1];
            }
            if (found == draws) {
                if (p.opcode == 0x2d) return false;
                continue;
            }
            const bool tile = found >= first_slice && found < past_slices;
            const bool resumed = restored.packet && found == past_slices + returned;
            const auto expected = resumed ? restored : found < 3 ? initial[found] : found < first_slice ? reused[found - 3] :
                                  tile ? slices[found - first_slice].draw : after_tiles[found - past_slices];
            if (found >= 2 && p.opcode == 0x64) {
                const auto entry = expected.entry;
                const auto n = p.pairs.size();
                const auto index = resumed ? gpu::restored_stream_first : found == 2 ? 24 : tile ? first(found - first_slice) : 0;
                matched_base = words[p.offset] == 0xc0036400 && n >= 2 &&
                    (n - 2) <= entry / 4 && p.address == entry - (n - 2) * 4 &&
                    p.pairs[n - 2] == vertex_base_offset && p.pairs[n - 1] == index;
            }
            if (p.opcode != 0x2d) continue;
            const auto count = resumed ? gpu::restored_stream_count :
                               found < 3 ? counts[found] : tile ? gpu::outer_stream_count : counts[0];
            if (command + p.offset * 4 != expected.packet ||
                words[p.offset] != 0xc0012d00 || p.payload[0] != count ||
                !gpu::typed_vertex_range(count, first_vertex) ||
                p.payload[1] != 2 || (found >= 2 && !matched_base)) return false;
            matched_base = false;
            ++found;
        }
        if (found != draws || matched_pixels != unsigned(inputs) + unsigned(rebound)) return false;
        if (following_draw) {
            std::array<uint8_t, 8> bytes{};
            if (engine.memory().read(following_entry, bytes) != cpu::CopyResult::ok ||
                std::bit_cast<uint64_t>(bytes) != ((24ull << 32) | vertex_base_offset)) return false;
        }
        ranges.push_back({command + slot, descriptors.size()});
        ranges.push_back({vertices, records.size()});
        if (stream_draw) {
            ranges.push_back({command + stream_slot, stream_descriptors.size()});
            ranges.push_back({stream, stream_records.size()});
        }
        if (following_draw) {
            ranges.push_back({command + following_slot, following_descriptors.size()});
            ranges.push_back({stream + stream_records.size(), following_records.size()});
        }
        auto static_range = [&](Reuse reuse, uint64_t offset) {
            std::array<uint8_t, 8> bytes{};
            if (engine.memory().read(reuse.entry, bytes) != cpu::CopyResult::ok ||
                std::bit_cast<uint64_t>(bytes) != vertex_base_offset) return false;
            ranges.push_back({command + offset, descriptors.size()});
            return true;
        };
        for (size_t i = 0; i < reuses; ++i)
            if (!static_range(reused[i], reuse_slots[i])) return false;
        for (size_t i = 0; i < slice_count; ++i) {
            std::array<uint8_t, 8> bytes{};
            if (engine.memory().read(slices[i].draw.entry, bytes) != cpu::CopyResult::ok ||
                std::bit_cast<uint64_t>(bytes) != outer_pair(i)) return false;
            ranges.push_back({command + outer_slot(i), stream_descriptors.size()});
            ranges.push_back({stream + first(i) * 32, slices[i].records.size()});
        }
        for (size_t i = 0; i < returned; ++i)
            if (!static_range(after_tiles[i], static_slots[i])) return false;
        if (rebound) ranges.push_back({stream_pixels.block.source, stream_pixels.block.bytes.size()});
        if (inputs) ranges.push_back({pixels.block.source, pixels.block.bytes.size()});
        if (restored.packet) {
            std::array<uint8_t, 8> pair{};
            if (engine.memory().read(restored.entry, pair) != cpu::CopyResult::ok ||
                std::bit_cast<uint64_t>(pair) != restored_pair) return false;
            ranges.push_back({command + restored_slot, stream_descriptors.size()});
            ranges.push_back({stream + restored_offset, restored_records.size()});
        }
        auto extent = [](const gpu::WordBuffer& b) -> gpu::BufferRange {
            return {b.address, b.words.size() * 4};
        };
        gpu::validate_ranges(extent(capture.commands), extent(capture.vertex), extent(capture.fragment), ranges);

        std::vector<gpu::Resource> pending;
        auto stage = [&](uint64_t address, std::span<const uint8_t> expected) {
            auto& r = pending.emplace_back(address, std::vector<uint8_t>(expected.size()));
            return engine.memory().read(address, r.bytes) == cpu::CopyResult::ok &&
                   std::ranges::equal(r.bytes, expected);
        };
        if (!stage(command + slot, descriptors) || !stage(vertices, records)) return false;
        if (stream_draw && (!stage(command + stream_slot, stream_descriptors) ||
                            !stage(stream, stream_records))) return false;
        if (following_draw && (!stage(command + following_slot, following_descriptors) ||
                               !stage(stream + stream_records.size(), following_records))) return false;
        for (size_t i = 0; i < reuses; ++i)
            if (!stage(command + reuse_slots[i], descriptors)) return false;
        for (size_t i = 0; i < slice_count; ++i)
            if (!stage(command + outer_slot(i), stream_descriptors) ||
                !stage(stream + first(i) * 32, slices[i].records)) return false;
        if (rebound && !stage(stream_pixels.block.source, stream_pixels.block.bytes)) return false;
        if (inputs && !stage(pixels.block.source, pixels.block.bytes)) return false;
        for (size_t i = 0; i < returned; ++i)
            if (!stage(command + static_slots[i], descriptors)) return false;
        if (restored.packet && (!stage(command + restored_slot, stream_descriptors) ||
                                !stage(stream + restored_offset, restored_records))) return false;
        capture.resources.reserve(ranges.size());
        for (auto& r : pending) capture.resources.push_back(std::move(r));
        return true;
    } catch (const gpu::Error&) {
        return false;
    }
};
}
