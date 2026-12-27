#pragma once
#include "scoped_indexed_shader.hpp"
#include "gpu/guest_surface_write.hpp"
#include "scoped_indexed_draw.hpp"
#include "scoped_indexed_compute.hpp"
#include "scoped_compute.hpp"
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
        QueueCompletion& completions) {
    const auto [draw_offset, copy_offset] = scoped_feedback_offsets(capture);
    ScopedResourceState fresh;
    auto extra = resource_detail::Snapshotter(engine, mappings, capture, shaders, fresh, nullptr)
                     .indexed_dependencies(draw_offset, copy_offset);
    if (!extra.missing.empty()) {
        const auto& range = extra.missing.front();
        throw gpu::Error{"missing_indexed_dependency", draw_offset, range.address, range.bytes, "resource"};
    }
    if (!extra.overflow.empty()) {
        const auto& resource = extra.overflow.front();
        throw gpu::Error{"indexed_dependency_overflow", draw_offset, resource.address,
                         resource.bytes.size(), "resource"};
    }
    const auto plan = plan_scoped_indexed(capture);
    // Validate the registered entry against paused memory, then decode the
    // same immutable bytes protected by the submission write journal.
    std::vector<ScopedDispatchState> dispatches;
    if (!plan.offscreen_draw) dispatches = capture_indexed_compute(capture, plan.dispatches,
            [&](services::Shader::ProgramPair pair) {
        const auto program = shaders.verified_program(engine.memory(), pair, owned);
        if (!program || pair[0] != 0x20c)
            throw std::runtime_error("unverified_indexed_compute");
        const auto entry = (uint64_t(pair[3] & 255) << 40) | (uint64_t(pair[1]) << 8);
        const auto offset = entry - program->record.code;
        const auto bytes = scoped_input(capture, program->record.code, program->sizes.code);
        if (offset > bytes.size() || bytes.size() - offset < 15 * sizeof(uint32_t))
            throw std::runtime_error("invalid_indexed_compute_entry");
        std::array<uint32_t, scoped_extra_words> prefix{};
        std::memcpy(prefix.data(), bytes.data() + offset, std::min<size_t>(bytes.size() - offset, sizeof(prefix)));
        const auto kind = decode_scoped_extra(prefix);
        if (kind != ScopedExtraKernel::buffer_x && kind != ScopedExtraKernel::buffer_xyzw &&
            !decode_scoped_image_store(prefix))
            throw std::runtime_error("unsupported_indexed_compute");
        return prefix;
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
    const auto draws = scoped_indexed_draws(capture, plan.handle, plan.index, target, width, height,
        &final_sh, plan.dispatches, plan.offscreen_draw ? &pass : nullptr);
    if ((plan.handle && draws.empty()) || draws.size() != plan.draws.size())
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
    FeedbackCopy feedback{};
    size_t launch = 0;
    std::vector<uint8_t> linear;
    stage_scoped_ordered(plan, journal, clock_ticks, [&](size_t offset) {
        if (offset == plan.offscreen_draw && plan.offscreen_draw) {
            feedback = stage_scoped_feedback_draw(engine, mappings, shaders, capture, pass, journal, owned);
        } else if (offset == plan.offscreen_dispatch && plan.offscreen_dispatch) {
            stage_scoped_feedback_copy(journal, feedback);
            if (!pass.sampled.empty()) {
                if (feedback.sampled.size > pass.sampled.size())
                    throw std::runtime_error("invalid_feedback_sample_range");
                journal.read_ordered_image(feedback.sampled.address,
                                           std::span(pass.sampled).first(feedback.sampled.size));
            }
        } else if (launch < dispatches.size() && dispatches[launch].offset == offset) {
            stage_scoped_compute(capture, dispatches[launch++], journal);
        } else if (!draws.empty() && offset == draws.back().offset) {
            // Display draws have immutable inputs and a single attachment.
            // Metal executes the batch in issue order before its final release.
            linear = gpu::render_scoped_indexed(width, height, inputs);
            std::vector<uint8_t> tiled(surface.size);
            if (engine.memory().read(target, tiled) != cpu::CopyResult::ok)
                throw std::runtime_error("unreadable_indexed_target");
            gpu::write_guest_surface(surface, linear, tiled);
            journal.stage_attachment(target, tiled);
            journal.stage(mask, std::vector<uint8_t>(mask_size, 0xff));
        }
    });
    if (launch != dispatches.size() || (plan.handle && linear.empty()))
        throw std::runtime_error("incomplete_indexed_work");
    const auto ticks = plan.handle ? counter() : 0;
    video.complete_graphics(completions, plan, ticks, [&] {
        journal.commit();
        registers = pending;
    });
    if (plan.handle && varied) *varied = gpu::indexed_rgb_varies(linear);
    return {plan.sync, plan.handle, plan.index, plan.argument};
}
}
