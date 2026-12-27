#pragma once
#include "scoped_release.hpp"
#include "scoped_resources.hpp"
#include "scoped_copy_extent.hpp"
#include "scoped_copy_layout.hpp"
#include "scoped_copy_plan.hpp"
#include "scoped_copy_shader.hpp"

namespace ps5::runtime::live_profile {
struct ScopedImageCopy {
    ScopedCopyLayout source, target;
    uint32_t sx, sy, dx, dy, layer, width, height;
};

inline uint32_t validate_image_copy_dispatch(const ScopedCopyShader& shader,
        const std::array<uint32_t,12>& c, const std::array<uint32_t,8>& destination) {
    const auto src = scoped_copy_shape(shader.source);
    const auto dst = scoped_copy_shape(destination);
    if (shader.source[3] >> 28 != 9 || (destination[3] >> 28) != (shader.array ? 13u : 9u) ||
        src.format != dst.format)
        throw std::runtime_error("invalid_scoped_copy_extent");
    return validate_copy_extent(c, shader.grid, src.width, src.height,
                                dst.width, dst.height, dst.layers, shader.array);
}

inline ScopedImageCopy plan_image_copy(const ScopedCopyShader& shader,
        const std::array<uint32_t,12>& c, const std::array<uint32_t,8>& destination) {
    const auto layer = validate_image_copy_dispatch(shader, c, destination);
    // Unsupported compression, mip storage or tiling must stop here, before
    // any image reads or journal writes, even for a valid dispatch.
    const auto src = scoped_copy_layout(shader.source);
    const auto dst = scoped_copy_layout(destination);
    validate_copy_ranges(src.address, src.slice_pitch, dst.address + layer * dst.slice_pitch,
                         dst.slice_pitch, shader.constants, shader.destination);
    return {src, dst, c[4], c[5], c[0], c[1], layer, c[8], c[9]};
}

// Both integer views have identical component order. Uncovered tile
// padding and pixels outside the shader's bounds keep their original bits.
inline void apply_image_copy(const ScopedImageCopy& op, std::span<const uint8_t> source,
                            std::span<uint8_t> destination) {
    if (source.size() != op.source.slice_pitch || destination.size() != op.target.slice_pitch)
        throw std::runtime_error("invalid_scoped_copy_storage");
    for (uint32_t y = 0; y < op.height; ++y)
        for (uint32_t x = 0; x < op.width; ++x)
            std::memcpy(destination.data() + op.target.offset(op.dx+x, op.dy+y),
                        source.data() + op.source.offset(op.sx+x, op.sy+y), op.source.pixel_bytes);
}

inline ScopedSyncResult execute_scoped_copy(cpu::Engine& engine, const services::ScopedMap& mappings,
        const services::ScopedShader& shaders, ScopedQueueRegisters& registers,
        gpu::SubmissionCapture& capture, uint64_t descriptor, auto&& clock_ticks, auto&& owned) {
    const auto plan = plan_scoped_copy(capture);
    if (plan.dispatches.size() > 32) throw std::runtime_error("scoped_copy_work_limit");
    ScopedResourceState fresh;
    const auto extra = resource_detail::Snapshotter(engine, mappings, capture, shaders, fresh, nullptr)
                           .copy_dependencies();
    if (!extra.missing.empty() || !extra.overflow.empty())
        throw std::runtime_error("incomplete_scoped_copy_dependencies");
    std::vector<gpu::Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
    ScopedQueueRegisters pending = registers;
    ScopedQueueRegisters::register_prefix(capture, pending);
    ScopedWriteSet journal(engine, mappings, capture, descriptor);
    size_t budget = 8u << 20;
    stage_scoped_ordered(plan, journal, clock_ticks, [&](size_t offset) {
        const auto shader = verified_scoped_copy(engine, shaders, capture, offset, owned, plan.dispatches);
        std::array<uint32_t,12> c;
        std::array<uint32_t,8> dst;
        std::memcpy(c.data(), gpu::resource_range(shader.constants, sizeof(c), memory).data(), sizeof(c));
        std::memcpy(dst.data(), gpu::resource_range(shader.destination, sizeof(dst), memory).data(), sizeof(dst));
        const auto op = plan_image_copy(shader, c, dst);
        if (op.source.slice_pitch > (4u << 20) || op.target.slice_pitch > (4u << 20) ||
            op.target.slice_pitch > budget || !mappings.owns_virtual(op.target.address, op.target.footprint))
            throw std::runtime_error("invalid_scoped_copy_allocation");
        budget -= op.target.slice_pitch;
        // Each launch binds exactly fourteen fresh compute user words.
        pending.update(0x240, shader.user);
        const auto out = op.target.address + op.layer * op.target.slice_pitch;
        std::vector<uint8_t> source(op.source.slice_pitch), target(op.target.slice_pitch);
        journal.read_ordered_image(op.source.address, source);
        if (!engine.gpu_readable(out, target.size()) ||
            engine.memory().read(out, target) != cpu::CopyResult::ok)
            throw std::runtime_error("unreadable_scoped_copy_image");
        apply_image_copy(op, source, target);
        journal.stage_dense_image(out, target);
    });
    journal.commit();
    registers = pending;
    return plan.sync;
}
}
