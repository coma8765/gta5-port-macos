#pragma once
#include "../gpu/scoped_indexed.hpp"
#include "scoped_shader_key.hpp"
#include "gpu/guest_surface_write.hpp"
#include "scoped_indexed_draw.hpp"
#include "scoped_indexed_compute.hpp"
#include "scoped_compute.hpp"
#include "scoped_feedback.hpp"
#include "scoped_indexed_plan.hpp"
#include "scoped_resources.hpp"
#include "scoped_video.hpp"
#include "scoped_release.hpp"

namespace ps5::runtime::live_profile {
// Exact compiler specialization keys, not an image or command-stream key.
// Any changed instruction, entry or allocation needs independent lowering.
inline void check_indexed_stage(const gpu::SubmissionCapture& capture, cpu::Engine& engine,
                                const services::ScopedShader& shaders, auto&& owned,
                                std::span<const uint8_t> code, uint32_t slot, size_t mask_bytes) {
    auto it = std::ranges::find_if(capture.resources, [&](const auto& r) {
        return code.data() == r.bytes.data() && code.size() == r.bytes.size();
    });
    if (it == capture.resources.end() || it->address % 256)
        throw std::runtime_error("invalid_indexed_entry");
    const auto addr = it->address;
    const auto registered = shaders.verified_program(engine.memory(),
        {slot, uint32_t(addr >> 8), slot + 1, uint32_t(addr >> 40)}, owned);
    if (!registered || registered->record.code != addr || registered->sizes.code != code.size())
        throw std::runtime_error("unverified_indexed_program");
    constexpr std::string_view primitive = "1194ac4628cfb90977b25179546658540ec592e1b89554cffac822ba046f7122";
    constexpr std::string_view pixel = "643cd3c278a60fa0a1c69d13eb6f2bb0ebc6297a936003c140812f53bfb91146";
    const auto key = scoped_shader_key(code);
    constexpr std::string_view coverage_vs = "2d2e86d5a74aa23de56dfd91645953a6adc4580d1920d26c685eab7087368f5f";
    constexpr std::string_view coverage_ps = "5a499d3bf0ca63b9bc31d89ae80df45ff3261227893cb0c1476ef1611477a480";
    // The rectangular variant has the same vertex instructions through
    // S_ENDPGM and a separate tint/coverage fragment program.
    constexpr std::string_view tint_vs = "a2d58865e2f8a12374b6a0b476f8736cb0fa6b079aab35220d87a6c0e9c13a21";
    constexpr std::string_view tint_ps = "9ebff5902ca95e76c8ca3c149df0bde91ad2267dd8612ae06da55a3082505770";
    constexpr std::string_view gradient_vs = "4c3cd5d2945d5676c637d0f2b7767b6272e991e414adbdd68c9ed2a788b53989";
    constexpr std::string_view gradient_ps = "40698a119573b07aba8ab0a1febe13bff7dcadc8dcc622adc062cd54bbd416b6";
    const auto expected = mask_bytes == 144 ? (slot == 0xc8 ? gradient_vs : gradient_ps) :
                          mask_bytes == 96 ? (slot == 0xc8 ? tint_vs : tint_ps) :
                          mask_bytes == 64 ? (slot == 0xc8 ? coverage_vs : coverage_ps) :
                          mask_bytes == 0 ? (slot == 0xc8 ? primitive : pixel) : std::string_view{};
    if (key != expected)
        throw std::runtime_error("unsupported_indexed_program");
}

inline ScopedSyncResult execute_scoped_indexed(cpu::Engine& engine, const services::ScopedMap& mappings,
        const services::ScopedShader& shaders, ScopedVideo& video, ScopedQueueRegisters& registers,
        gpu::SubmissionCapture& capture, uint64_t descriptor, auto&& clock_ticks,
        auto&& owned, auto&& counter, bool* varied, const services::ScopedVm& vm,
        gpu::IndexedPresentation* display_request) {
    const auto [draw_offset, copy_offset] = scoped_feedback_offsets(capture);
    ScopedResourceState fresh;
    auto extra = resource_detail::Snapshotter(engine, mappings, capture, shaders, fresh, nullptr)
                     .indexed_dependencies(draw_offset, copy_offset);
    if (!extra.missing.empty() || !extra.overflow.empty())
        throw std::runtime_error("incomplete_indexed_dependencies");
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
    video.validate_surface(engine, mappings, plan.handle, plan.index);
    const auto& group = *video.registration(plan.handle);
    const auto attr = std::bit_cast<std::array<uint32_t,20>>(group.attribute);
    const auto width = attr[3], height = attr[4];
    const auto target = group.addresses[plan.index];
    const gpu::OfflineDisplay display{plan.handle, width, height, group.addresses, attr[1], attr[5], attr[8]};
    display.validate();
    const auto surface = gpu::rgba_tiles(target, width, height);
    if (attr[1] || attr[8] || surface.size > (64u << 20))
        throw std::runtime_error("unsupported_indexed_display");
    indexed_detail::Bank final_sh;
    OffscreenBindings pass{};
    pass.draw = plan.offscreen_draw;
    pass.dispatch = plan.offscreen_dispatch;
    const auto draws = scoped_indexed_draws(capture, plan.handle, plan.index, target, width, height,
        &final_sh, plan.dispatches, plan.offscreen_draw ? &pass : nullptr);
    if (draws.empty() || draws.size() != plan.draws.size())
        throw std::runtime_error("incomplete_indexed_draws");
    const auto mask = draws.front().mask_address;
    const auto mask_size = draws.front().mask_bytes;
    std::vector<gpu::ScopedIndexedDraw> inputs;
    for (const auto& draw : draws) {
        if (draw.offset != plan.draws[inputs.size()] || draw.mask_address != mask ||
            draw.mask_bytes != mask_size)
            throw std::runtime_error("inconsistent_indexed_attachment");
        check_indexed_stage(capture, engine, shaders, owned, draw.vertex_code, 0xc8, draw.coverage.size());
        check_indexed_stage(capture, engine, shaders, owned, draw.fragment_code, 8, draw.coverage.size());
        inputs.push_back({draw.indices, draw.vertices, draw.vertex_uniform, draw.fragment_uniform, draw.texture, draw.coverage});
    }
    auto pending = registers;
    // The binder folds direct and indirect writes in issue order. Only
    // persistent user-data banks survive this self-contained draw pass.
    for (const auto& [reg, value] : final_sh)
        (void)pending.update(reg, std::span(&value, 1));
    ScopedWriteSet journal(engine, mappings, capture, descriptor, &vm);
    if (plan.offscreen_draw)
        stage_scoped_feedback(engine, mappings, shaders, capture, pass, journal, owned);
    // Remaining dispatches only accept independent stores. All indexed inputs are
    // immutable, and the journal publishes compute, attachment and sync
    // writes together after rendering succeeds.
    for (const auto& state : dispatches)
        stage_scoped_compute(capture, state, journal);
    // Fully opaque first-pass coverage is checked by Metal. Preserve tile
    // padding and mark the fully materialized, uncompressed surface expanded
    // (AnyPS5 Draw.cpp materializeCmaskClearOf).
    if (display_request) *display_request = {target,width,height,{}};
    auto linear = gpu::render_scoped_indexed(width, height, inputs, display_request);
    std::vector<uint8_t> tiled(surface.size);
    if (engine.memory().read(target, tiled) != cpu::CopyResult::ok)
        throw std::runtime_error("unreadable_indexed_target");
    gpu::write_guest_surface(surface, linear, tiled);
    journal.stage_attachment(target, tiled);
    journal.stage(mask, std::vector<uint8_t>(mask_size, 0xff));
    stage_scoped_indexed_sync(plan, journal, clock_ticks);
    const auto ticks = counter();
    journal.commit();
    registers = pending;
    video.retire_validated_flip(plan.index, plan.argument, ticks);
    if (varied) *varied = gpu::indexed_rgb_varies(linear);
    return plan.sync;
}
}
