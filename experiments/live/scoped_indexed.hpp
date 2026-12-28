#pragma once
#include "scoped_indexed_shader.hpp"
#include "ordered_color.hpp"
#include "scoped_indexed_live.hpp"
#include "scoped_indexed_work.hpp"
#include "scoped_feedback.hpp"
#include "scoped_graphics.hpp"
#include "scoped_indexed_plan.hpp"
#include "scoped_resources.hpp"
#include "scoped_video.hpp"
#include "../gpu/offline_display.hpp"
#include "scoped_release.hpp"

namespace ps5::runtime::live_profile {
inline ScopedGraphicsResult execute_scoped_indexed(cpu::Engine& engine, const services::ScopedMap& mappings,
        const services::ScopedShader& shaders, ScopedVideo& video, ScopedQueueRegisters& registers,
        gpu::SubmissionCapture& capture, uint64_t descriptor, auto&& clock_ticks,
        auto&& owned, auto&& counter, bool* varied, const services::ScopedVm& vm,
        QueueCompletion& completions, IndexedDispatchAudit* audit,
        IndexedLiveQueue& indexed_queue) {
    bool independent_inputs = false;
    const auto [draw_offset, copy_offset] = scoped_feedback_offsets(capture, &independent_inputs);
    ScopedResourceState fresh;
    resource_detail::Snapshotter inputs_snapshot(engine,mappings,capture,shaders,fresh,nullptr,nullptr,std::ref(owned));
    auto extra = independent_inputs ? inputs_snapshot.indexed_dependencies(draw_offset,copy_offset,&vm)
                                    : inputs_snapshot.display_dependencies(vm,draw_offset,copy_offset);
    if (!extra.missing.empty()) {
        const auto& range = extra.missing.front();
        throw gpu::Error{extra.first_failure, draw_offset, range.address, range.bytes, "resource"};
    }
    if (!extra.overflow.empty()) {
        const auto& resource = extra.overflow.front();
        throw gpu::Error{"indexed_dependency_overflow", draw_offset, resource.address,
                         resource.bytes.size(), "resource"};
    }
    const auto plan = plan_scoped_indexed(capture);
    ScopedIndexedWork work;
    if (!plan.offscreen_draw)
        work = capture_indexed_work(capture, plan.dispatches, [&](auto pair) {
            return shaders.verified_program(engine.memory(), pair, owned);
        });
    uint32_t width{}, height{};
    uint64_t target{};
    gpu::TiledSurface surface{};
    if (plan.handle) {
        target = video.validate_render_wait(engine, mappings, plan.handle, plan.index);
        const auto& group = *video.registration(plan.handle);
        const auto attr = std::bit_cast<std::array<uint32_t,20>>(group.attribute);
        width = attr[3];
        height = attr[4];
        const gpu::OfflineDisplay display{plan.handle, width, height, group.addresses, attr[1], attr[5], attr[8], group.start};
        display.validate();
        surface = gpu::rgba_tiles(target, width, height);
        if (attr[1] || attr[8] || surface.size > (64u << 20))
            throw std::runtime_error("unsupported_indexed_display");
    }
    indexed_detail::Bank final_sh;
    OffscreenBindings pass{};
    pass.draw = plan.offscreen_draw;
    pass.dispatch = plan.offscreen_dispatch;
    std::vector<IndexedPassBindings> passes;
    const bool independent = !plan.handle && !plan.draws.empty();
    auto next_raster = indexed_queue.pending(capture,independent);
    const auto draws = scoped_indexed_draws(capture, plan.handle, plan.index, target, width, height,
        &final_sh, plan.dispatches, plan.offscreen_draw ? &pass : nullptr,
        independent ? &passes : nullptr);
    if ((plan.handle && draws.empty()) || draws.size() + passes.size() != plan.draws.size())
        throw std::runtime_error("incomplete_indexed_draws");
    IndexedShaderLibrary programs;
    const auto mask = draws.empty() ? 0 : draws.front().mask_address;
    const auto mask_size = draws.empty() ? 0 : draws.front().mask_bytes;
    std::vector<gpu::ScopedIndexedDraw> inputs;
    for (const auto& draw : draws) {
        if (draw.offset != plan.draws[inputs.size()] || draw.mask_address != mask ||
            draw.mask_bytes != mask_size)
            throw std::runtime_error("inconsistent_indexed_attachment");
        inputs.push_back(programs.prepare(draw, [&](uint32_t slot, uint32_t low, uint32_t high) {
            const char* reason = nullptr;
            std::vector<uint8_t> header;
            const auto program = shaders.verified_program(engine.memory(), {slot,low,slot+1,high},
                                                           owned, &reason, &header);
            if (!program) throw std::runtime_error(reason);
            const auto& record = program->record;
            const auto& stage = slot == 8 ? draw.fragment : draw.vertex;
            if (record.header != stage.header.address || stage.header.bytes != header ||
                record.type != (slot == 8 ? 1 : 2) || record.code != stage.code.address ||
                program->sizes.code != stage.code.bytes.size())
                throw std::runtime_error("mismatched_indexed_shader_header");
            std::vector<uint8_t> current(program->sizes.code);
            if (engine.memory().read(record.code, current) != cpu::CopyResult::ok || current != stage.code.bytes)
                throw std::runtime_error("changed_indexed_shader_code");
            return stage;
        }));
    }
    auto pending = registers;
    // The binder folds direct and indirect writes in issue order. Only
    // persistent user-data banks survive this self-contained draw pass.
    for (const auto& [reg, value] : final_sh)
        (void)pending.update(reg, std::span(&value, 1));
    ScopedWriteSet journal(engine, mappings, capture, descriptor, &vm);
    for (const auto& draw : draws)
        journal.protect_vertex_matrix(draw.matrix_address,draw.vertex_uniform);
    FeedbackCopy feedback{};
    auto execute = [&](size_t offset) {
        if (offset == plan.offscreen_draw && plan.offscreen_draw) {
            if (audit) ++audit->feedback_dispatches;
            feedback = stage_scoped_feedback_draw(engine, mappings, shaders, capture, pass, journal, owned, audit);
        } else if (offset == plan.offscreen_dispatch && plan.offscreen_dispatch) {
            stage_scoped_feedback_copy(journal, feedback);
            if (!pass.sampled.empty()) {
                if (feedback.sampled.size > pass.sampled.size())
                    throw std::runtime_error("invalid_feedback_sample_range");
                journal.read_ordered_image(feedback.sampled.address,
                                           std::span(pass.sampled).first(feedback.sampled.size));
            }
        } else {
            work.stage(engine, mappings, capture, journal, offset);
        }
    };
    std::vector<uint8_t> linear;
    if (independent) {
        // No implicit compiler, cache lookup or fallback when unbound.
        indexed_queue.stage(engine, mappings, capture, descriptor, plan, journal, clock_ticks, work, passes);
    } else {
        linear = stage_ordered_color(plan, journal, surface, clock_ticks, execute, [&](auto original) {
            return prepare_indexed_display(journal, surface, original, mask, mask_size, inputs);
        }, audit);
    }
    if (work.next != work.launches.size() || (plan.handle && linear.empty()))
        throw std::runtime_error("incomplete_indexed_work");
    const auto ticks = plan.handle ? counter() : 0;
    video.complete_graphics(completions, plan, ticks, [&] {
        journal.commit();
        registers = pending;
        indexed_queue.publish(std::move(next_raster));
    });
    if (plan.handle && audit) ++audit->shared_flips;
    if (plan.handle && varied) *varied = gpu::indexed_rgb_varies(linear);
    return {plan.sync, plan.handle, plan.index, plan.argument};
}
}
