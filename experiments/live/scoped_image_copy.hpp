#pragma once
#include "scoped_release.hpp"
#include "scoped_resources.hpp"
#include "scoped_copy_layout.hpp"
#include "scoped_copy_plan.hpp"
#include "scoped_copy_shader.hpp"

namespace ps5::runtime::live_profile {
struct ScopedImageCopy {
    ScopedCopyLayout source, target;
    uint32_t sx, sy, dx, dy, layer, width, height;
};

inline ScopedImageCopy plan_image_copy(const ScopedCopyShader& shader,
        const std::array<uint32_t,12>& c, const std::array<uint32_t,8>& destination) {
    const auto src = scoped_copy_layout(shader.source);
    const auto dst = scoped_copy_layout(destination);
    auto fits = [](uint32_t origin, uint32_t extent, uint32_t size) {
        return extent && origin < size && extent <= size - origin;
    };
    if (shader.source[3] >> 28 != 9 || (destination[3] >> 28) != (shader.array ? 13u : 9u) ||
        src.format != dst.format || !fits(c[4], c[8], src.width) || !fits(c[5], c[9], src.height) ||
        !fits(c[0], c[8], dst.width) || !fits(c[1], c[9], dst.height) ||
        c[2] >= dst.layers || c[10] != 1 ||
        shader.grid != std::array<uint32_t,3>{(c[8]+7)/8, (c[9]+7)/8, 1})
        throw std::runtime_error("invalid_scoped_copy_extent");
    return {src, dst, c[4], c[5], c[0], c[1], c[2], c[8], c[9]};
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
    std::vector<ScopedImageCopy> copies;
    size_t budget = 8u << 20;
    for (const auto offset : plan.dispatches) {
        const auto shader = decode_scoped_copy(capture, offset);
        const auto program = shaders.verified_program(engine.memory(),
            {0x20c, uint32_t(shader.entry >> 8), 0x20d, uint32_t(shader.entry >> 40)}, owned);
        if (!program || program->record.code != shader.entry || program->sizes.code != shader.code_bytes)
            throw std::runtime_error("unverified_scoped_copy_shader");
        std::array<uint32_t,12> c;
        std::array<uint32_t,8> dst;
        std::memcpy(c.data(), gpu::resource_range(shader.constants, sizeof(c), memory).data(), sizeof(c));
        std::memcpy(dst.data(), gpu::resource_range(shader.destination, sizeof(dst), memory).data(), sizeof(dst));
        const auto op = plan_image_copy(shader, c, dst);
        if (op.source.slice_pitch > (4u << 20) || op.target.slice_pitch > (4u << 20) ||
            op.target.slice_pitch > budget || !mappings.owns_virtual(op.target.address, op.target.footprint))
            throw std::runtime_error("invalid_scoped_copy_allocation");
        budget -= op.target.slice_pitch;
        journal.protect_image(op.source.address, op.source.slice_pitch);
        copies.push_back(op);
        // Each launch binds exactly fourteen fresh compute user words.
        pending.update(0x240, shader.user);
    }
    for (const auto& op : copies) {
        const auto out = op.target.address + op.layer * op.target.slice_pitch;
        std::vector<uint8_t> source(op.source.slice_pitch), target(op.target.slice_pitch);
        if (!engine.gpu_readable(out, target.size()) ||
            engine.memory().read(op.source.address, source) != cpu::CopyResult::ok ||
            engine.memory().read(out, target) != cpu::CopyResult::ok)
            throw std::runtime_error("unreadable_scoped_copy_image");
        apply_image_copy(op, source, target);
        journal.stage_dense_image(out, target);
    }
    stage_scoped_indexed_sync(plan, journal, clock_ticks);
    journal.commit();
    registers = pending;
    return plan.sync;
}
}
