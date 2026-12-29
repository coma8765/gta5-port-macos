#pragma once
#include "scoped_release.hpp"
#include "scoped_resources.hpp"
#include "scoped_copy_extent.hpp"
#include "scoped_copy_layout.hpp"
#include "scoped_copy_plan.hpp"
#include "scoped_copy_shader.hpp"
#include "scoped_dcc_copy.hpp"
#include "scoped_linear_copy.hpp"
#include "scoped_constant_pixel.hpp"

namespace ps5::runtime::live_profile {
struct ScopedImageCopy {
    ScopedCopyLayout source, target;
    uint32_t sx, sy, dx, dy, layer, width, height;
};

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

// Diagnose disjoint backing separately from a hole without granting
// split access. Only report the dispatch word and size, never a guest VA.
inline void require_copy_mapping(const services::ScopedMap& mappings, gpu::BufferRange range,
                                 size_t offset, const char* stage) {
    if (mappings.owns_virtual(range.address, range.bytes)) return;
    const bool covered = mappings.covers_virtual(range.address, range.bytes);
    throw gpu::Error{covered ? "scoped_copy_split_mapping" : "scoped_copy_unmapped_range",
                     offset, 0, range.bytes, stage};
}

inline void check_copy_allocation(const ScopedImageCopy& op,
                                  size_t offset, size_t budget) {
    if (op.source.slice_pitch > (4u << 20))
        throw gpu::Error{"scoped_copy_plane_limit", offset, 0, op.source.slice_pitch, "source_slice"};
    if (op.target.slice_pitch > (4u << 20))
        throw gpu::Error{"scoped_copy_plane_limit", offset, 0, op.target.slice_pitch, "target_slice"};
    if (op.target.slice_pitch > budget)
        throw gpu::Error{"scoped_copy_batch_budget", offset, 0, op.target.slice_pitch, "target_slice"};
}

// Both output planes share the existing rollback and stale-memory checks.
// A failure during staging leaves all guest bytes unpublished.
inline void stage_dcc_copy(ScopedWriteSet& journal, const services::ScopedMap& mappings,
                           const ScopedDccCopy& op, size_t& budget, size_t offset) try {
    if (journal.closed || &mappings!=&journal.mappings)
        throw std::runtime_error("invalid_scoped_copy_journal");
    journal.verify_owners();
    const auto bytes = op.target.color.bytes + op.target.keys.bytes;
    const auto prior = journal.dcc_transfers.find(op.target.color.address);
    // Charge the padded pair once. Later dispatches update only mip zero
    // of their selected layer, after checking the complete pending planes.
    if (prior==journal.dcc_transfers.end() && bytes > budget)
        throw gpu::Error{"scoped_copy_batch_budget", offset, 0, bytes, "dcc_target_planes"};
    auto read = [&](gpu::BufferRange r, bool output, const char* stage) {
        require_copy_mapping(mappings, r, offset, stage);
        std::vector<uint8_t> data(r.bytes);
        if (output) journal.read_wave_range(r.address, data, true);
        else journal.read_dcc_copy_source(r.address, data, r.address==op.source.keys.address, offset);
        return data;
    };
    const auto source = read(op.source.color, false, "dcc_source_color");
    const auto keys = read(op.source.keys, false, "dcc_source_keys");
    if (prior!=journal.dcc_transfers.end()) {
        journal.begin();
        const auto& entry=prior->second;
        if (op.mip_offset!=entry.mip_offset || op.mip_bytes!=entry.mip_bytes ||
            op.slice_bytes!=entry.slice_bytes)
            throw std::runtime_error("mismatched_scoped_copy_planes");
        auto plane=[&](size_t index,gpu::BufferRange range) {
            const auto& write=journal.writes.at(index);
            if (write.owned || write.address!=range.address || write.size!=range.bytes)
                throw std::runtime_error("mismatched_scoped_copy_planes");
            journal.check_target(write.address,write.size);
            // append(dense) reserves each entire plane against ordinary
            // stores. Only its own reservation may overlap the new version.
            size_t reservations=0;
            for (const auto& r:journal.immutable) {
                if (!journal.overlaps(write.address,write.size,r.address,r.bytes)) continue;
                if (r.address!=write.address || r.bytes!=write.size || ++reservations>1)
                    throw std::runtime_error("scoped_write_input_alias");
            }
            if (!reservations) throw std::runtime_error("mismatched_scoped_copy_planes");
            for (const auto& [base,surface]:journal.captured)
                if (journal.overlaps(write.address,write.size,base,surface.bytes))
                    throw std::runtime_error("scoped_write_input_alias");
            return std::span(journal.pending).subspan(write.offset,write.size);
        };
        auto color=plane(entry.color,op.target.color);
        auto metadata=plane(entry.keys,op.target.keys);
        apply_dcc_copy(op,source,keys,color,metadata);
        journal.closed=false;
        return;
    }
    const auto initial = read(op.target.color, true, "dcc_target_color");
    const auto initial_keys = read(op.target.keys, true, "dcc_target_keys");
    auto target = initial;
    auto metadata = initial_keys;
    apply_dcc_copy(op, source, keys, target, metadata);
    const auto first=journal.writes.size();
    // Retained array outputs share the journal's attachment ceiling.
    // Keep the independent batch copy limit, including both planes, and
    // leave the dense compute allowance for producers and their refills.
    if (target.empty() || target.size()>(4u<<20) || target.size()%65536 ||
        op.target.color.address%65536 || metadata.empty() || metadata.size()>(4u<<20) ||
        op.target.keys.address%256 || bytes>(64u<<20)-journal.attachment_bytes-journal.captured_bytes)
        throw std::runtime_error("invalid_scoped_attachment");
    journal.attachment_bytes+=bytes;
    journal.begin();
    journal.append(op.target.color.address,target,false,true,nullptr,initial);
    journal.begin();
    journal.append(op.target.keys.address,metadata,false,true,nullptr,initial_keys);
    journal.dcc_transfers.emplace(op.target.color.address,ScopedWriteSet::DccTransfer{
        first,first+1,op.mip_offset,op.mip_bytes,op.slice_bytes});
    budget-=bytes;
} catch (...) { journal.discard(); throw; }

// Full, uncompressed linear integer copies. The copy ISA and its
// scalar ranges have already been proved by bind_scoped_copy.
inline void stage_linear_transfer(ScopedWriteSet& journal, const ScopedCopyShader& shader,
        const std::array<uint32_t,12>& c, const std::array<uint32_t,8>& dst, size_t& budget) try {
    validate_image_copy_dispatch(shader,c,dst);
    const auto src=scoped_copy_shape(shader.source);
    const auto out=scoped_copy_shape(dst);
    const auto address=[](auto& d){return (uint64_t(d[0])<<8)|(uint64_t(d[1]&255)<<40);};
    const auto from=address(shader.source), to=address(dst);
    const auto w=src.width, h=src.height;
    const bool rg=src.format==27;
    if (shader.array || w!=out.width || h!=out.height || c[8]!=w || c[9]!=h ||
        !std::ranges::equal(shader.source,std::span(shader.user).first<8>()) ||
        shader.constants!=gpu::Float4Buffer(std::span(shader.user).subspan<8,4>(),3).address() ||
        shader.destination!=(uint64_t(shader.user[12])|(uint64_t(shader.user[13])<<32)))
        throw std::runtime_error("invalid_scoped_linear_copy");
    const auto bytes=size_t(w)*h*(rg ? 4 : 1);
    if (rg) validate_linear_copy(shader.user,c,dst,shader.grid,from,to,w,h);
    else {
        // R8_UINT, X001, linear mip zero with a 256-byte aligned pitch.
        auto valid=[&](const auto& d) {
            return address(d) && !(address(d)%65536) && (d[1]&~255u)==0xc0500000 &&
                   d[3]==0x90000204 && !d[4] && d[5]==0x700000 && !d[6] && !d[7];
        };
        if (src.format!=5 || w%256 || bytes%65536 || !valid(shader.source) || !valid(dst))
            throw std::runtime_error("invalid_scoped_linear_copy");
        gpu::check_resource_range(from,bytes);
        gpu::check_resource_range(to,bytes);
        validate_copy_ranges(from,bytes,to,bytes,shader.constants,shader.destination);
        validate_copy_ranges(to,bytes,from,bytes,shader.constants,shader.destination);
    }
    if (bytes>(4u<<20) || bytes>budget)
        throw gpu::Error{"scoped_copy_batch_budget",shader.dispatch_offset,0,bytes,"target_slice"};
    std::vector<uint8_t> data(bytes);
    journal.read_copy_slice(from,data,shader.dispatch_offset);
    if (rg) {
        const auto surface=gpu::color_tiles(to,w,h,gpu::TiledPixelFormat::rg16_float);
        journal.stage_rg16_transfer(surface,feedback_tile(surface,data));
    } else {
        // Full linear R8 stores cover the complete aligned slice. Reuse
        // the same reservation, tile checks and ordered forwarding as a
        // standard copy without granting a larger destination view.
        journal.check_standard_view({to,bytes},shader.dispatch_offset);
        journal.stage_standard_slice(to,data);
    }
    budget-=bytes;
} catch (...) { journal.discard(); throw; }

inline void stage_image_copy(cpu::Engine& engine, const services::ScopedMap& mappings,
        ScopedWriteSet& journal, const ScopedCopyShader& shader,
        std::span<const gpu::Snapshot> memory, size_t& budget) {
    std::array<uint32_t,12> c;
    std::array<uint32_t,8> dst;
    std::memcpy(c.data(), gpu::resource_range(shader.constants, sizeof(c), memory).data(), sizeof(c));
    std::memcpy(dst.data(), gpu::resource_range(shader.destination, sizeof(dst), memory).data(), sizeof(dst));
    if ((shader.source[6] | dst[6]) & (1u << 21)) {
        stage_dcc_copy(journal, mappings, plan_dcc_copy(shader, c, dst), budget, shader.dispatch_offset);
        return;
    }
    if (shader.source[3]==0x9000022c || shader.source[3]==0x90000204)
        return stage_linear_transfer(journal,shader,c,dst,budget);
    const auto op = plan_image_copy(shader, c, dst);
    check_copy_allocation(op, shader.dispatch_offset, budget);
    journal.check_standard_view({op.target.address,op.target.footprint}, shader.dispatch_offset);
    budget -= op.target.slice_pitch;
    const auto out = op.target.address + op.layer * op.target.slice_pitch;
    std::vector<uint8_t> source(op.source.slice_pitch), target(op.target.slice_pitch);
    journal.read_copy_slice(op.source.address,source,shader.dispatch_offset);
    if (!engine.gpu_readable(out, target.size()) ||
        engine.memory().read(out, target) != cpu::CopyResult::ok)
        throw std::runtime_error("unreadable_scoped_copy_image");
    apply_image_copy(op, source, target);
    journal.stage_standard_slice(out, target);
}

inline ScopedSyncResult execute_scoped_copy(cpu::Engine& engine, const services::ScopedMap& mappings,
        const services::ScopedShader& shaders, ScopedQueueRegisters& registers,
        gpu::SubmissionCapture& capture, uint64_t descriptor, auto&& clock_ticks, auto&& owned,
        const services::ScopedVm& vm) {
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
    ScopedWriteSet journal(engine, mappings, capture, descriptor, &vm);
    size_t budget = 8u << 20;
    stage_scoped_ordered(plan, journal, clock_ticks, [&](size_t offset) {
        const auto shader = verified_scoped_copy(engine, shaders, capture, offset, owned, plan.dispatches);
        stage_image_copy(engine, mappings, journal, shader, memory, budget);
        pending.update(0x240, shader.user);
    });
    journal.commit();
    registers = pending;
    return plan.sync;
}
}
