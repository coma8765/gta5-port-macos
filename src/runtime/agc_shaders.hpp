#pragma once
#include "gpu/indexed_compute.hpp"
#include "gpu/submission.hpp"
#include "services/shader.hpp"

#include <algorithm>
#include <cstring>
#include <set>
#include <utility>

namespace ps5::runtime {
// Validate the combined layout and GPU permissions before reading any new payload.
inline bool append_agc_resources(cpu::Engine& engine, gpu::SubmissionCapture& capture,
                                 std::span<const gpu::BufferRange> additional) {
    if (capture.resources.size() > gpu::max_submission_resources ||
        additional.size() > gpu::max_submission_resources - capture.resources.size()) return false;
    std::vector<gpu::BufferRange> ranges;
    for (const auto& resource : capture.resources)
        ranges.push_back({resource.address, resource.bytes.size()});
    ranges.insert(ranges.end(), additional.begin(), additional.end());
    auto extent = [](const gpu::WordBuffer& b) -> gpu::BufferRange {
        return {b.address, b.words.size() * sizeof(gpu::Word)};
    };
    gpu::validate_ranges(extent(capture.commands), extent(capture.vertex), extent(capture.fragment), ranges);
    for (const auto& range : additional)
        if (!engine.gpu_readable(range.address, range.bytes)) return false;
    std::vector<gpu::Resource> pending;
    for (auto range : additional) {
        gpu::Resource resource{range.address, std::vector<uint8_t>(range.bytes)};
        if (engine.memory().read(range.address, resource.bytes) != cpu::CopyResult::ok) return false;
        pending.push_back(std::move(resource));
    }
    capture.resources.reserve(ranges.size());
    for (auto& resource : pending) capture.resources.push_back(std::move(resource));
    return true;
}

// Combine the verified indirect SH table with direct compute bindings.
// Each shader points to an entry within its code section. Snapshot the
// original section, including bytes before the entry, without assigning a
// single vertex or fragment stage to a potentially multi-draw submission.
inline bool capture_agc_shaders(cpu::Engine& engine, const services::Shader& shaders,
                                gpu::SubmissionCapture& capture,
                                std::span<const gpu::BufferRange> sh_tables) try {
    using Pair = services::Shader::ProgramPair;
    // The observed DCB has a single SH slot in its allocation tail.
    if (sh_tables.size() > gpu::max_submission_resources || !capture.vertex.words.empty() || !capture.fragment.words.empty())
        return false;
    gpu::validate_submission(capture);
    auto program_lo = [](uint32_t reg) {
        const auto& registers = services::Shader::program_registers;
        return reg && std::ranges::find(registers, reg) != registers.end();
    };
    std::set<Pair> programs;
    if (sh_tables.empty()) {
        // With no indirect SH slot, require a self-contained direct dispatch.
        // No opaque packet or unavailable table may act as a program binding.
        if (!capture.resources.empty()) return false;
        gpu::indexed_dispatch({capture.commands.words, {}}, capture.commands.address);
    }
    // Keep each packet independently decodable, and accept only ordered
    // contiguous snapshots within the single SH allocation.
    uint64_t next{}, remaining = 4096;
    for (const auto& table : sh_tables) {
        if ((next && next != table.address) || table.bytes > remaining ||
            table.address > UINT64_MAX - table.bytes) return false;
        next = table.address + table.bytes;
        remaining -= table.bytes;
        if (!table.address || table.address % 4 || !table.bytes || table.bytes % 8 || table.bytes > 4096)
            return false;
        const auto it = std::ranges::find(capture.resources, table.address, &gpu::Resource::address);
        if (it == capture.resources.end() || it->bytes.size() != table.bytes) return false;
        for (size_t i = 0; i < table.bytes; i += 8) {
            uint32_t reg;
            std::memcpy(&reg, it->bytes.data() + i, 4);
            if (reg && program_lo(reg - 1)) return false; // Orphaned HI.
            if (!program_lo(reg)) continue;
            if (table.bytes - i < sizeof(Pair)) return false;
            Pair pair;
            std::memcpy(pair.data(), it->bytes.data() + i, sizeof(pair));
            if (pair[2] != reg + 1) return false;
            programs.insert(pair);
            if (programs.size() > gpu::max_submission_resources) return false;
            i += 8;
        }
    }
    // The compute list writes its LO/HI registers in one SET_SH_REG run.
    // Inspect packet boundaries so user data and opaque payloads cannot
    // masquerade as bindings. Each observed dispatch follows its own list.
    std::vector<gpu::Snapshot> snapshots;
    for (const auto& resource : capture.resources)
        snapshots.push_back({resource.address, resource.bytes});
    const auto& words = capture.commands.words;
    constexpr auto lo = services::Shader::program_registers[0];
    bool compute_bound = false;
    for (const auto& packet : gpu::inspect({words, snapshots})) {
        if (packet.opcode == 0x15) {
            if (!compute_bound || words[packet.offset] != 0xc0031500u) return false;
            compute_bound = false;
            continue;
        }
        if (packet.opcode != 0x76) continue;
        const auto first = packet.payload[0];
        const auto values = packet.payload.subspan(1);
        const auto end = first + values.size();
        // A direct graphics program replacement would invalidate the
        // indirect snapshot. Only direct compute programs are verified.
        for (auto reg : services::Shader::program_registers)
            if (reg && reg != lo && first <= reg + 1 && end > reg) return false;
        if (end <= lo || first > lo + 1) continue;
        if (first > lo || end <= lo + 1 || compute_bound || (words[packet.offset] & 0xff)) return false;
        programs.insert(Pair{lo, values[lo - first], lo + 1, values[lo + 1 - first]});
        if (programs.size() > gpu::max_submission_resources) return false;
        compute_bound = true;
    }
    if (compute_bound || programs.empty()) return false;
    std::vector<gpu::BufferRange> ranges;
    auto add = [&](uint64_t address, size_t size) {
        for (const auto& range : ranges)
            if (range.address == address) return range.bytes == size;
        if (ranges.size() == gpu::max_submission_resources) return false;
        ranges.push_back({address, size});
        return true;
    };
    for (const auto& pair : programs) {
        const auto program = shaders.verified_program(engine.memory(), pair);
        if (!program || !add(program->record.header, program->sizes.header) ||
            !add(program->record.code, program->sizes.code)) return false;
    }
    return append_agc_resources(engine, capture, ranges);
} catch (const gpu::Error&) {
    return false;
}
}
