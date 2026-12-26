#pragma once

#include "gpu/shader/indexed_program.hpp"
#include "gpu/shader/depth_export.hpp"
#include "gpu/indexed_segments.hpp"
#include "scoped_history.hpp"
#include "services/scoped_shader.hpp"

#include <set>

namespace ps5::runtime::live_profile {
// Only for entries produced by depth_pass_packets. Its CX push/clear,
// disabled write masks, DB_SHADER_CONTROL and alpha checks establish
// AnyPS5 State.cpp::PixelProgramSkipped even with a bound fragment shader.
// DrawDecode.cpp selects the null fragment in that case. Keep complete
// local program bindings authenticated, without executing that fragment.
inline void visit_scoped_depth_programs(const gpu::SubmissionCapture& capture,
                                        const gpu::IndexedSegments& plan, auto&& check) {
    using Stage = gpu::IndexedProgramStage;
    for (const auto& [offset,state] : plan.depth_entries) {
        const auto lo = gpu::register_value(state,0x2c08);
        const auto hi = gpu::register_value(state,0x2c09);
        if (lo.has_value() != hi.has_value())
            throw gpu::Error{"unproven_depth_shader_state",offset};
        if (lo && (*lo || *hi)) check(state,Stage::pixel,offset);
        check(state,Stage::primitive,offset);
        const auto code = gpu::program_detail::from_registers(capture.resources,Stage::primitive,state,offset);
        gpu::require_depth_exports(code.instructions(),offset);
    }
}

// Commit receives a freshly reduced plan. Rebind every depth dependency
// against this capture and require the allocation pair from live validation.
inline void check_scoped_depth_programs(const gpu::SubmissionCapture& capture,
        const gpu::IndexedSegments& plan, const std::set<gpu::Address>& programs,
        const ScopedRegisterHistory& history) {
    if (plan.depth_entries.empty()) return;
    history.check_depth_entry();
    visit_scoped_depth_programs(capture,plan,[&](const auto& state, auto stage, size_t offset) {
        const auto bound = gpu::program_detail::from_registers(capture.resources,stage,state,offset);
        if (!programs.contains(bound.header_address) || !programs.contains(bound.code_address))
            throw gpu::Error{"unverified_offscreen_program",offset,bound.entry,0,"resource"};
    });
}

// The queue is reduced from capture while guest execution remains paused.
// Repeated bindings may share this proof only within the same submission.
inline std::set<gpu::Address> verify_scoped_offscreen_programs(cpu::Engine& engine, const services::ScopedShader& shaders,
                                             const gpu::SubmissionCapture& capture,
                                             const gpu::IndexedQueue& queue, auto&& owned,
                                             const gpu::IndexedSegments* plan = nullptr) {
    using Stage = gpu::IndexedProgramStage;
    std::set<gpu::Address> allocations;
    std::set<services::Shader::ProgramPair> verified;
    auto verify = [&](const auto& registers, Stage stage, size_t offset) {
        const auto reg = gpu::indexed_program_register(stage);
        const auto lo = gpu::register_value(registers, 0x2c00 + reg);
        const auto hi = gpu::register_value(registers, 0x2c00 + reg + 1);
        if (!lo || !hi) throw gpu::Error{"missing_indexed_program_register", offset, 0, 0, "resource"};
        const services::Shader::ProgramPair pair{reg, *lo, reg+1, *hi};
        if (stage == Stage::primitive && shaders.fused_address(*lo,*hi)) {
            const auto gs = gpu::register_value(registers,0x2c88);
            const auto gs_hi = gpu::register_value(registers,0x2c89);
            if (!gs || !gs_hi || !shaders.fused_entries_match(engine.memory(),*lo,*hi,*gs,*gs_hi))
                throw gpu::Error{"invalid_fused_program_pair",offset};
        }
        if (!verified.insert(pair).second) return;

        // The pair selects an entry, which can be inside the allocation.
        // Both proofs must agree on the full allocation, including its prefix.
        const auto bound = gpu::bind_indexed_program(capture.resources, stage, *lo, *hi, offset);
        const auto live = shaders.verified_program(engine.memory(), pair, owned);
        if (!live || live->record.type != uint8_t(stage) ||
            live->record.header != bound.header_address || live->sizes.header != bound.header.size() ||
            live->record.code != bound.code_address || live->sizes.code != bound.code.size() ||
            !engine.gpu_readable(bound.code_address, bound.code.size()))
            throw gpu::Error{"unverified_offscreen_program", offset, bound.entry, 0, "resource"};
        auto compare = [&](gpu::Address address, std::span<const uint8_t> expected) {
            std::vector<uint8_t> current(expected.size());
            if (engine.memory().read(address, current) != cpu::CopyResult::ok ||
                !std::ranges::equal(current, expected))
                throw gpu::Error{"changed_offscreen_program", offset, address, expected.size(), "resource"};
        };
        compare(bound.header_address, bound.header);
        compare(bound.code_address, bound.code);
        allocations.insert(bound.header_address);
        allocations.insert(bound.code_address);
    };
    if (plan) visit_scoped_depth_programs(capture,*plan,verify);
    for (const auto& step : queue.steps) {
        if (const auto* draw = std::get_if<gpu::IndexedDrawStep>(&step)) {
            verify(draw->registers, Stage::primitive, draw->indices.draw_offset);
            verify(draw->registers, Stage::pixel, draw->indices.draw_offset);
        } else if (const auto* grid = std::get_if<gpu::GridStep>(&step)) {
            verify(grid->registers, Stage::compute, grid->offset);
        }
    }
    return allocations;
}
}
