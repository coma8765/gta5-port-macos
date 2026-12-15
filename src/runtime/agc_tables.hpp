#pragma once
#include "gpu/submission.hpp"
#include "ps5/cpu.hpp"

#include <array>
#include <map>
#include <utility>

namespace ps5::runtime {
// The caller owns a paused guest, a checked command-only snapshot and the
// verified DCB allocation tail [tail_begin, tail_end). Only the observed
// register allocations are eligible. Opaque Type 3 packets stay undecoded.
inline bool capture_agc_tables(cpu::Engine& engine, gpu::SubmissionCapture& capture,
                               uint64_t tail_begin, uint64_t tail_end,
                               std::vector<gpu::BufferRange>* sh_tables = nullptr) try {
    if (!capture.resources.empty() || !capture.vertex.words.empty() || !capture.fragment.words.empty() ||
        !tail_begin || tail_begin >= tail_end || ((tail_begin | tail_end) & 3)) return false;
    gpu::validate_submission(capture);
    const auto& commands = capture.commands;
    const auto& words = commands.words;
    const auto bytes = words.size() * sizeof(gpu::Word);
    if (!commands.address || commands.address > tail_begin || bytes > tail_begin - commands.address ||
        !engine.gpu_readable(commands.address, bytes)) return false;

    // CX, SH and UC each occupy a distinct 4 KiB slot descending from top.
    // After a draw the guest restarts each list at the next pair. Keep
    // packet boundaries so shader LO/HI checks cannot span two draws.
    constexpr uint64_t slot = 4096;
    struct Slot {
        uint64_t used{};
        std::map<uint64_t, uint64_t> extents;
    };
    // The surface wrapper allocates one more CX page below the three
    // 512-byte descriptor blocks. It leaves six unused pairs at top.
    constexpr uint64_t relocated = 4 * slot + 3 * 512;
    constexpr uint64_t prefix = slot - 6 * 8;
    // A fourth descriptor block separates the relocated surface page
    // from the page opened for the 32 interpolant pairs.
    constexpr uint64_t interpolants = relocated + 512 + slot;
    // Two nested draws, eleven viewport draws and the static draw
    // each reserve a descriptor block before the next CX allocation.
    constexpr uint64_t after_static = interpolants + 14 * 512 + slot;
    std::array<Slot, 6> ranges{};
    struct Relocation {
        size_t index;
        uint64_t offset, previous_bytes, closing_bytes, minimum_pairs;
    };
    // A matching total alone does not establish an interpolant split.
    // Its final packet must contain all 27 pairs at the expected offset.
    constexpr std::array pages{
        Relocation{3, relocated, prefix, 0, 16},
        Relocation{4, interpolants, (458 + 27) * 8, 27 * 8, 32},
        Relocation{5, after_static, (478 + 27) * 8, 27 * 8, 32},
    };
    size_t unique{};
    for (size_t i = 0; i < words.size();) {
        const auto header = words[i];
        const size_t length = 2 + ((header >> 16) & 0x3fff);
        if ((header >> 30) != 3 || length > words.size() - i) return false;
        const auto start = i;
        i += length;
        size_t index;
        switch ((header >> 8) & 0xff) {
        case 0x9f: index = 0; break;
        case 0x63: index = 1; break;
        case 0x64: index = 2; break;
        default: continue;
        }
        if (length != 5 || (header & 0xff) || words[start + 3] != 0x80000000u) return false;
        const auto address = uint64_t(words[start + 1]) | (uint64_t(words[start + 2]) << 32);
        const auto count = words[start + 4];
        auto offset = (index + 1) * slot;
        if (!count || count > slot / 8 || offset > tail_end - tail_begin) return false;
        if (index == 0) {
            for (const auto& page : pages) {
                const auto& current = ranges[index];
                if (address >= tail_end - offset) {
                    // Once a later page is live, only exact repeats of
                    // earlier extents are legal. The size is checked below.
                    if (ranges[page.index].used && !current.extents.contains(address)) return false;
                    break;
                }
                if (page.offset > tail_end - tail_begin || current.used != page.previous_bytes ||
                    (page.closing_bytes && (current.extents.empty() ||
                        current.extents.rbegin()->second != page.closing_bytes))) return false;
                index = page.index;
                offset = page.offset;
                if (!ranges[index].used && count < page.minimum_pairs) return false;
            }
        }
        auto& range = ranges[index];
        const uint64_t size = count * 8;
        if (const auto old = range.extents.find(address); old != range.extents.end()) {
            if (old->second != size) return false;
            continue;
        }
        if (address != tail_end - offset + range.used || size > slot - range.used ||
            ++unique > gpu::max_submission_resources) return false;
        range.extents.emplace(address, size);
        range.used += size;
    }

    std::vector<gpu::BufferRange> tables, shaders;
    for (size_t i = 0; i < ranges.size(); ++i) {
        for (const auto& [address, size] : ranges[i].extents) {
            if (!engine.gpu_readable(address, size)) return false;
            tables.push_back({address, size});
            if (i == 1) shaders.push_back({address, size});
        }
    }
    if (tables.empty()) return false;
    gpu::validate_ranges({commands.address, bytes}, {}, {}, tables);
    std::vector<gpu::Resource> resources;
    for (const auto& range : tables) {
        gpu::Resource resource{range.address, std::vector<uint8_t>(range.bytes)};
        if (engine.memory().read(range.address, resource.bytes) != cpu::CopyResult::ok) return false;
        resources.push_back(std::move(resource));
    }
    capture.resources = std::move(resources);
    if (sh_tables) *sh_tables = std::move(shaders);
    return true;
} catch (const gpu::Error&) {
    return false;
}
}
