#pragma once

#include "runtime/agc_buffers.hpp"
#include "runtime/agc_dynamic.hpp"
#include "runtime/agc_draw_inputs.hpp"
#include "services/direct_memory.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <map>

namespace ps5::runtime {

// Dynamic capture authority. This deliberately does not reuse the fixed live
// profile table layout: every indirect packet in the submitted prefix is
// inventoried and the state records are checked against that inventory.
inline bool capture_dynamic_submission(cpu::Engine& engine, const services::DirectMemory& direct,
                                       const services::Shader& shaders, gpu::SubmissionCapture& capture,
                                       const DynamicAgcState& state,
                                       DynamicVertexAuthority* authority = nullptr) try {
    if (capture.origin != gpu::Origin::live || !capture.commands.address || capture.commands.words.empty()) return false;
    const auto& baseline = state.baseline();
    const auto& draw = state.last_draw();
    if (!baseline || !draw || baseline->generation != state.generation() || draw->generation != state.generation() ||
        baseline->dcb != draw->dcb || capture.commands.address != baseline->bottom ||
        baseline->cursor < baseline->bottom || baseline->cursor > baseline->top ||
        capture.commands.words.size() < baseline->words.size() ||
        !std::ranges::equal(baseline->words,
                            std::span(capture.commands.words).first(baseline->words.size()))) return false;
    const auto bytes = capture.commands.words.size() * sizeof(gpu::Word);
    if (bytes > gpu::max_submission_bytes || capture.commands.words.size() > gpu::max_submission_words)
        return false;
    if (!direct.mapped(baseline->bottom, baseline->top - baseline->bottom) ||
        !engine.gpu_readable(baseline->bottom, bytes) || draw->dcb != baseline->dcb ||
        draw->draw_packet < baseline->bottom || draw->draw_packet > baseline->bottom + bytes ||
        draw->draw_end < draw->draw_packet || draw->draw_end - draw->draw_packet != 12 ||
        draw->draw_end > baseline->bottom + bytes)
        return false;

    std::array<uint8_t, 32> descriptor_bytes{};
    if (engine.memory().read(baseline->dcb, descriptor_bytes) != cpu::CopyResult::ok) return false;
    const auto descriptor = std::bit_cast<std::array<uint64_t, 4>>(descriptor_bytes);
    const auto submitted_end = capture.commands.address + bytes;
    if (descriptor[0] != baseline->bottom || descriptor[1] != baseline->top ||
        descriptor[0] > descriptor[2] || descriptor[2] > descriptor[3] || descriptor[3] > descriptor[1] ||
        descriptor[2] != submitted_end || descriptor[2] - descriptor[0] != bytes ||
        descriptor[2] - descriptor[0] > gpu::max_submission_bytes)
        return false;
    std::vector<uint32_t> live_words(capture.commands.words.size());
    if (engine.memory().read(baseline->bottom,
            {reinterpret_cast<uint8_t*>(live_words.data()), bytes}) != cpu::CopyResult::ok ||
        live_words != capture.commands.words)
        return false;
    std::array<uint8_t, 12> live_draw{};
    if (engine.memory().read(draw->draw_packet, live_draw) != cpu::CopyResult::ok ||
        std::bit_cast<std::array<uint32_t, 3>>(live_draw) !=
            std::array<uint32_t, 3>{0xc0012d00, draw->draw_count, 2})
        return false;

    struct Range { uint32_t header; uint64_t packet, table, bytes; uint32_t count; };
    std::vector<Range> inventory;
    constexpr uint64_t table_budget = 65536ull * sizeof(gpu::Word);
    uint64_t table_bytes = 0;
    std::optional<std::pair<uint64_t, uint32_t>> final_draw;
    for (size_t i = 0; i < capture.commands.words.size();) {
        const auto header = capture.commands.words[i];
        const auto type = header >> 30;
        if (type != 3 && !(type == 2 && header == 0x80000000u)) return false;
        const size_t length = type == 3 ? 2 + ((header >> 16) & 0x3fffu) : 1;
        if (!length || length > capture.commands.words.size() - i) return false;
        if (type != 3) {
            i += length;
            continue;
        }
        if (((header >> 8) & 0xffu) == 0x2du) {
            if (length != 3 || capture.commands.words[i + 2] != 2) return false;
            final_draw = std::pair{baseline->bottom + i * sizeof(gpu::Word), capture.commands.words[i + 1]};
            i += length;
            continue;
        }
        if (length < 5 || (header != indirect::cx && header != indirect::sh && header != indirect::uc)) {
            i += length;
            continue;
        }
        const auto table = uint64_t(capture.commands.words[i + 1]) |
                           (uint64_t(capture.commands.words[i + 2]) << 32);
        const auto count = capture.commands.words[i + 4];
        if (capture.commands.words[i + 3] != 0x80000000u) return false;
        const uint64_t table_size = uint64_t(count) * 8;
        if (!table || (table & 3) || !count || count > 0x3fff || table_size > descriptor[1] - descriptor[3] ||
            table < descriptor[3] || table > descriptor[1] - table_size ||
            table_size > table_budget - table_bytes || !engine.gpu_readable(table, table_size)) return false;
        if (table < descriptor[2] && descriptor[3] < table + uint64_t(count) * 8) return false;
        table_bytes += table_size;
        inventory.push_back({header, baseline->bottom + i * sizeof(gpu::Word), table, table_size, count});
        i += length;
    }
    if (!final_draw || final_draw->first != draw->draw_packet || final_draw->second != draw->draw_count)
        return false;
    auto lists = state.snapshot_lists();
    std::ranges::sort(lists, {}, &DynamicListSnapshot::packet);
    for (const auto& list : lists) {
        const auto it = std::ranges::lower_bound(inventory, list.packet, {}, &Range::packet);
        if (it == inventory.end() || it->packet != list.packet || it->header != list.header ||
            it->table != list.table || it->count != list.count ||
            list.dcb != baseline->dcb || list.pending || !list.drawn ||
            list.count > list.capacity || list.capacity > (UINT64_MAX - list.table) / 8 ||
            !engine.gpu_readable(list.table, list.capacity * 8) || list.table > UINT64_MAX - it->bytes)
            return false;
    }
    for (const auto& item : inventory) {
        if (item.packet < baseline->cursor) continue;
        const auto it = std::ranges::lower_bound(lists, item.packet, {}, &DynamicListSnapshot::packet);
        if (it == lists.end() || it->packet != item.packet || it->header != item.header) return false;
    }
    std::vector<gpu::BufferRange> packet_ranges;
    for (const auto& item : inventory) {
        if (item.table < baseline->bottom + bytes && baseline->bottom < item.table + item.bytes) return false;
        packet_ranges.push_back({item.table, item.bytes});
    }
    std::ranges::sort(packet_ranges, [](const auto& left, const auto& right) {
        return left.address != right.address ? left.address < right.address : left.bytes < right.bytes;
    });
    std::vector<gpu::BufferRange> ranges;
    for (const auto& range : packet_ranges) {
        if (!range.bytes) continue;
        if (!ranges.empty() && range.address == ranges.back().address && range.bytes != ranges.back().bytes)
            return false;
        if (!ranges.empty() && range.address <= ranges.back().address + ranges.back().bytes) {
            const auto end = std::max(ranges.back().address + ranges.back().bytes, range.address + range.bytes);
            ranges.back().bytes = end - ranges.back().address;
        } else ranges.push_back(range);
    }
    std::vector<gpu::BufferRange> shader_ranges;
    size_t proven_programs = 0;
    for (const auto& item : inventory) {
        if (item.header != indirect::sh) continue;
        std::vector<uint8_t> table(item.bytes);
        if (engine.memory().read(item.table, table) != cpu::CopyResult::ok) return false;
        std::vector<uint32_t> words(table.size() / 4);
        std::memcpy(words.data(), table.data(), table.size());
        for (size_t i = 0; i + 1 < words.size();) {
            const auto reg = words[i];
            const auto reg_it = std::ranges::find(services::Shader::program_registers, reg);
            const bool known_lo = reg_it != services::Shader::program_registers.end() && *reg_it != 0;
            if (!known_lo) {
                if (reg && std::ranges::any_of(services::Shader::program_registers,
                                                [&](auto lo) { return lo && lo + 1 == reg; })) return false;
                i += 2;
                continue;
            }
            if (i + 3 >= words.size() || words[i + 2] != reg + 1) return false;
            const services::Shader::ProgramPair pair{reg, words[i + 1], words[i + 2], words[i + 3]};
            const auto program = shaders.verified_program(engine.memory(), pair);
            if (!program) return false;
            ++proven_programs;
            if (!program->record.header || !program->record.code ||
                !engine.gpu_readable(program->record.header, program->sizes.header) ||
                !engine.gpu_readable(program->record.code, program->sizes.code)) return false;
            shader_ranges.push_back({program->record.header, program->sizes.header});
            shader_ranges.push_back({program->record.code, program->sizes.code});
            i += 4;
        }
    }
    if (std::ranges::any_of(inventory, [](const auto& item) { return item.header == indirect::sh; }) &&
        !proven_programs) return false;
    // SET_SH_REG packets are the direct compute/graphics binding form.  Keep
    // packet boundaries authoritative: values in an opaque payload cannot
    // manufacture a shader pair.
    for (size_t i = 0; i < capture.commands.words.size();) {
        const auto header = capture.commands.words[i];
        const auto type = header >> 30;
        if (type != 3) {
            if (type != 2 || header != 0x80000000u) return false;
            ++i;
            continue;
        }
        const auto length = 2 + ((header >> 16) & 0x3fffu);
        if (length > capture.commands.words.size() - i) return false;
        if (((header >> 8) & 0xffu) != 0x76u) {
            i += length;
            continue;
        }
        if (length < 3) return false;
        const auto first = capture.commands.words[i + 1];
        const auto count = length - 2;
        if (first > UINT32_MAX - count) return false;
        const auto end = first + count;
        for (const auto lo : services::Shader::program_registers) {
            if (!lo) continue;
            const auto hi = lo + 1;
            if (first <= hi && hi < end && !(first <= lo && lo < end)) return false;
            if (first <= lo && lo < end && hi >= end) return false;
            if (first > lo || lo + 1 >= end) continue;
            const services::Shader::ProgramPair pair{
                lo, capture.commands.words[i + 2 + lo - first],
                hi, capture.commands.words[i + 2 + hi - first]};
            const auto program = shaders.verified_program(engine.memory(), pair);
            if (!program || !program->record.header || !program->record.code ||
                !engine.gpu_readable(program->record.header, program->sizes.header) ||
                !engine.gpu_readable(program->record.code, program->sizes.code)) return false;
            ++proven_programs;
            shader_ranges.push_back({program->record.header, program->sizes.header});
            shader_ranges.push_back({program->record.code, program->sizes.code});
        }
        i += length;
    }
    if (!proven_programs) return false;
    std::ranges::sort(shader_ranges, [](const auto& left, const auto& right) {
        return left.address != right.address ? left.address < right.address : left.bytes < right.bytes;
    });
    std::vector<gpu::BufferRange> exact_shaders;
    for (const auto& range : shader_ranges) {
        if (!range.bytes) return false;
        if (!exact_shaders.empty() && range.address == exact_shaders.back().address) {
            if (range.bytes != exact_shaders.back().bytes) return false;
            continue;
        }
        exact_shaders.push_back(range);
    }
    // Keep exact shader header/code extents because downstream lookup is by
    // registered base and size. Only indirect table intervals are coalesced.
    for (const auto& shader : exact_shaders) {
        for (const auto& table : ranges) {
            if (shader.address < table.address + table.bytes && table.address < shader.address + shader.bytes)
                return false;
        }
    }
    ranges.insert(ranges.end(), exact_shaders.begin(), exact_shaders.end());
    gpu::validate_ranges({capture.commands.address, bytes}, {}, {}, ranges);
    std::vector<gpu::Resource> staged;
    for (const auto& range : ranges) {
        gpu::Resource resource{range.address, std::vector<uint8_t>(range.bytes)};
        if (engine.memory().read(range.address, resource.bytes) != cpu::CopyResult::ok) return false;
        staged.push_back(std::move(resource));
    }
    if (inventory.empty()) return false;
    capture.resources = std::move(staged);
    if (authority)
        *authority = {baseline->dcb, baseline->generation, baseline->bottom, baseline->top, descriptor[2],
                      descriptor[3] ? descriptor[3] : descriptor[1]};
    return true;
} catch (const gpu::Error&) {
    return false;
}
}
