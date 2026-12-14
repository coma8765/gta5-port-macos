#pragma once
#include "gpu/submission.hpp"
#include "services/shader.hpp"

#include <algorithm>
#include <cstring>
#include <set>
#include <utility>

namespace ps5::runtime {
// Consume only SH lists identified by the verified indirect-table capture.
// Each shader points to an entry within its code section. Snapshot the
// original section, including bytes before the entry, without assigning a
// single vertex or fragment stage to a potentially multi-draw submission.
inline bool capture_agc_shaders(cpu::Engine& engine, const services::Shader& shaders,
                                gpu::SubmissionCapture& capture,
                                std::span<const gpu::BufferRange> sh_tables) try {
    using Pair = services::Shader::ProgramPair;
    // The observed DCB has a single SH slot in its allocation tail.
    if (sh_tables.size() != 1 || !capture.vertex.words.empty() || !capture.fragment.words.empty())
        return false;
    gpu::validate_submission(capture);
    auto program_lo = [](uint32_t reg) {
        const auto& registers = services::Shader::program_registers;
        return reg && std::ranges::find(registers, reg) != registers.end();
    };
    std::set<Pair> programs;
    const auto table = sh_tables.front();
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
    if (programs.empty()) return false;
    std::vector<gpu::BufferRange> ranges;
    for (const auto& resource : capture.resources)
        ranges.push_back({resource.address, resource.bytes.size()});
    const auto first = ranges.size();
    auto add = [&](uint64_t address, size_t size) {
        for (const auto& range : std::span(ranges).subspan(first))
            if (range.address == address) return range.bytes == size;
        if (ranges.size() == gpu::max_submission_resources || !engine.gpu_readable(address, size))
            return false;
        ranges.push_back({address, size});
        return true;
    };
    for (const auto& pair : programs) {
        const auto program = shaders.verified_program(engine.memory(), pair);
        if (!program || !add(program->record.header, program->sizes.header) ||
            !add(program->record.code, program->sizes.code)) return false;
    }
    auto extent = [](const gpu::WordBuffer& b) -> gpu::BufferRange {
        return {b.address, b.words.size() * sizeof(gpu::Word)};
    };
    gpu::validate_ranges(extent(capture.commands), extent(capture.vertex), extent(capture.fragment), ranges);
    std::vector<gpu::Resource> pending;
    for (auto range : std::span(ranges).subspan(first)) {
        gpu::Resource resource{range.address, std::vector<uint8_t>(range.bytes)};
        if (engine.memory().read(range.address, resource.bytes) != cpu::CopyResult::ok) return false;
        pending.push_back(std::move(resource));
    }
    capture.resources.reserve(ranges.size());
    for (auto& resource : pending) capture.resources.push_back(std::move(resource));
    return true;
} catch (const gpu::Error&) {
    return false;
}
}
