#pragma once
#include "gpu/submission.hpp"
#include "ps5/cpu.hpp"

#include <array>
#include <utility>

namespace ps5::runtime {
// The caller owns a paused guest, a checked command-only snapshot and the
// verified DCB allocation tail [tail_begin, tail_end). Only the three observed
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
    // Each finalized packet refers to a prefix of its slot, in register pairs.
    constexpr uint64_t slot = 4096;
    std::array<gpu::BufferRange, 3> ranges{};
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
        const auto offset = (index + 1) * slot;
        if (!count || count > slot / 8 || offset > tail_end - tail_begin ||
            address != tail_end - offset) return false;
        auto& range = ranges[index];
        if (range.bytes && range.bytes != count * 8) return false;
        range = {address, count * 8};
    }

    std::vector<gpu::BufferRange> tables, shaders;
    for (size_t i = 0; i < ranges.size(); ++i) {
        const auto range = ranges[i];
        if (!range.bytes) continue;
        if (!engine.gpu_readable(range.address, range.bytes)) return false;
        tables.push_back(range);
        if (i == 1) shaders.push_back(range);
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
