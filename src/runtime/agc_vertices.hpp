#pragma once
#include "gpu/submission.hpp"
#include "services/direct_memory.hpp"

#include <array>
#include <bit>

namespace ps5::runtime {
// One observed draw per DCB reset. PS5S v1 cannot describe successive
// versions of the same descriptor slot. A second draw disqualifies this
// stage without disturbing the command, register or shader snapshots.
class AgcVertices {
    static constexpr uint64_t capacity = 4 * 1024 * 1024;
    static constexpr uint64_t slot = capacity - 3 * 4096 - 512;
    using Descriptors = std::array<uint8_t, 32>;
    using Records = std::array<uint8_t, 192>;
    bool seen{};
    uint64_t command{}, draw{}, vertices{};
    Descriptors descriptors{};
    Records records{};

    static bool readable(cpu::Engine& engine, const services::DirectMemory& memory,
                         uint64_t base, uint64_t data) {
        // DirectMemory only admits disjoint, whole session allocations.
        // There is no release or remap within this session.
        return memory.mapped(base, capacity) && memory.mapped(data, 65536) &&
               engine.gpu_readable(base, capacity) && engine.gpu_readable(data, sizeof(Records));
    }

public:
    // Called after valid_vertex_config and the checked DRAW_INDEX_AUTO
    // return. Only the pinned upload site supplies the vertex allocation.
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

    // Called on the paused submission. A later downward allocation may
    // extend below our slot, but the live slot and data must still match.
    bool append(cpu::Engine& engine, const services::DirectMemory& memory,
                gpu::SubmissionCapture& capture, uint64_t down, uint64_t top) const try {
        const auto& words = capture.commands.words;
        if (!command || capture.origin != gpu::Origin::live || capture.commands.address != command ||
            top != command + capacity || down < command || down > command + slot || down % 4 ||
            words.size() > (down - command) / 4 ||
            capture.resources.size() > gpu::max_submission_resources - 2 ||
            !readable(engine, memory, command, vertices)) return false;
        gpu::validate_submission(capture);

        std::vector<gpu::Snapshot> snapshots;
        std::vector<gpu::BufferRange> ranges;
        for (const auto& r : capture.resources) {
            snapshots.push_back({r.address, r.bytes});
            ranges.push_back({r.address, r.bytes.size()});
        }
        bool found = false;
        for (const auto& p : gpu::inspect({words, snapshots})) {
            if (p.opcode != 0x2d) continue;
            if (found || command + p.offset * 4 != draw || words[p.offset] != 0xc0012d00 ||
                p.payload[0] != 6 || p.payload[1] != 2) return false;
            found = true;
        }
        if (!found) return false;
        ranges.push_back({command + slot, descriptors.size()});
        ranges.push_back({vertices, records.size()});
        auto extent = [](const gpu::WordBuffer& b) -> gpu::BufferRange {
            return {b.address, b.words.size() * 4};
        };
        gpu::validate_ranges(extent(capture.commands), extent(capture.vertex), extent(capture.fragment), ranges);

        Descriptors current{};
        Records data{};
        if (engine.memory().read(command + slot, current) != cpu::CopyResult::ok || current != descriptors ||
            engine.memory().read(vertices, data) != cpu::CopyResult::ok || data != records) return false;
        gpu::Resource a{command + slot, {current.begin(), current.end()}};
        gpu::Resource b{vertices, {data.begin(), data.end()}};
        capture.resources.reserve(ranges.size());
        capture.resources.push_back(std::move(a));
        capture.resources.push_back(std::move(b));
        return true;
    } catch (const gpu::Error&) {
        return false;
    }
};
}
