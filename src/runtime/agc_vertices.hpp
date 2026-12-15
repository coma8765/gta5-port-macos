#pragma once
#include "gpu/submission.hpp"
#include "services/direct_memory.hpp"

#include <algorithm>
#include <array>
#include <bit>

namespace ps5::runtime {
// One initial draw and optionally one streamed draw in a different slot.
// PS5S v1 cannot describe successive versions of a reused slot. Reject the
// whole vertex stage on ambiguity, preserving earlier diagnostic stages.
class AgcVertices {
    static constexpr uint64_t capacity = 4 * 1024 * 1024;
    static constexpr uint64_t slot = capacity - 3 * 4096 - 512;
    static constexpr uint64_t stream_slot = slot - 512, stream_mapping = 38 * 65536;
    using Descriptors = std::array<uint8_t, 32>;
    using Records = std::array<uint8_t, 192>;
    bool seen{};
    uint64_t command{}, draw{}, vertices{};
    Descriptors descriptors{};
    Records records{};
    uint64_t stream_draw{}, stream{};
    Descriptors stream_descriptors{};
    std::array<uint8_t, 24 * 32> stream_records{};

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
    // Only the 24 records consumed by this packet belong in the capture.
    void remember_stream(cpu::Engine& engine, const services::DirectMemory& memory, uint64_t base,
                         uint64_t packet, uint64_t tail, uint64_t data, const Descriptors& staged) {
        const bool eligible = command && command == base && !stream_draw;
        seen = true;
        command = 0; // Never fall back to the first draw on a failed publication.
        if (!eligible || tail != base + stream_slot || packet < draw + 12 || packet > tail - 12 ||
            packet % 4 || !readable(engine, memory, base, vertices) ||
            !stream_readable(engine, memory, data)) return;
        const auto views = std::bit_cast<std::array<uint64_t, 4>>(staged);
        for (unsigned i : {0u, 2u})
            if (views[i] != ((32ull << 48) | (data + i * 8)) || uint32_t(views[i+1]) != 76800)
                return;
        if (engine.memory().read(tail, stream_descriptors) != cpu::CopyResult::ok ||
            stream_descriptors != staged ||
            engine.memory().read(data, stream_records) != cpu::CopyResult::ok) return;
        command = base;
        stream_draw = packet;
        stream = data;
    }

    // Called on the paused submission. A later downward allocation may
    // extend below our slot, but the live slot and data must still match.
    bool append(cpu::Engine& engine, const services::DirectMemory& memory,
                gpu::SubmissionCapture& capture, uint64_t down, uint64_t top) const try {
        const auto& words = capture.commands.words;
        const size_t draws = stream_draw ? 2 : 1;
        if (!command || capture.origin != gpu::Origin::live || capture.commands.address != command ||
            top != command + capacity || down < command ||
            down > command + (stream_draw ? stream_slot : slot) || down % 4 ||
            words.size() > (down - command) / 4 ||
            capture.resources.size() > gpu::max_submission_resources - draws * 2 ||
            (stream_draw && !stream_readable(engine, memory, stream)) ||
            !readable(engine, memory, command, vertices)) return false;
        gpu::validate_submission(capture);

        std::vector<gpu::Snapshot> snapshots;
        std::vector<gpu::BufferRange> ranges;
        for (const auto& r : capture.resources) {
            snapshots.push_back({r.address, r.bytes});
            ranges.push_back({r.address, r.bytes.size()});
        }
        size_t found = 0;
        for (const auto& p : gpu::inspect({words, snapshots})) {
            if (p.opcode != 0x2d) continue;
            if (found == draws || command + p.offset * 4 != (found ? stream_draw : draw) ||
                words[p.offset] != 0xc0012d00 || p.payload[0] != (found ? 24 : 6) ||
                p.payload[1] != 2) return false;
            ++found;
        }
        if (found != draws) return false;
        ranges.push_back({command + slot, descriptors.size()});
        ranges.push_back({vertices, records.size()});
        if (stream_draw) {
            ranges.push_back({command + stream_slot, stream_descriptors.size()});
            ranges.push_back({stream, stream_records.size()});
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
        capture.resources.reserve(ranges.size());
        for (auto& r : pending) capture.resources.push_back(std::move(r));
        return true;
    } catch (const gpu::Error&) {
        return false;
    }
};
}
