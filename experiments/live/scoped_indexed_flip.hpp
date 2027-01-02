#pragma once

#include "gpu/indexed_attachment.hpp"
#include "scoped_indexed_plan.hpp"
#include "scoped_video.hpp"

namespace ps5::runtime::live_profile::indexed_detail {
// Compare each draw's effective CX state, including high address words.
// An independent draw plane cannot borrow any registered display storage.
inline gpu::BufferRange check_flip_attachment(const services::VideoBuffers::Registration& group,
        uint32_t slot, const ScopedResourceRegisters& state, size_t offset) try {
    const auto target = gpu::indexed_attachment_from_cx([&](uint32_t reg) {
        auto it = state.cx.find(reg);
        if (it == state.cx.end()) throw gpu::Error{"missing_indexed_display_register",offset};
        return it->second;
    });
    const auto attr = std::bit_cast<std::array<uint32_t,20>>(group.attribute);
    if (!group.compressed() || !group.contains(slot) ||
        target.format != gpu::IndexedAttachmentFormat::rgb10a2_dcc ||
        target.color.address != group.addresses[slot-group.start] ||
        target.width != attr[3] || target.height != attr[4] ||
        target.color.bytes != group.surface_size() || target.keys.bytes != group.metadata_size())
        throw gpu::Error{"mismatched_indexed_display_attachment",offset};
    auto disjoint = [&](uint64_t base, uint64_t bytes) {
        if (base < target.keys.address + target.keys.bytes && target.keys.address < base + bytes)
            throw gpu::Error{"aliased_indexed_draw_metadata",offset};
    };
    for (auto base : group.addresses) disjoint(base,target.color.bytes);
    for (auto base : group.metadata) disjoint(base,target.keys.bytes);
    return target.keys;
} catch (gpu::Error& e) {
    e.offset = offset;
    throw;
}

// Run only on the initial, flat, command-only path. Snapshotter checks
// operands in issue order and must still reject unknown compute layouts
// before following any user pointer. No journal or presentation ticket.
inline void inspect_indexed_flip(cpu::Engine& engine, const services::ScopedMap& mappings,
        const services::ScopedShader& shaders, const ScopedVideo& video, const gpu::SubmissionCapture& root,
        uint64_t descriptor, const services::ScopedVm& vm, resource_detail::ShaderOwner owned,
        const scoped_detail::IndexedFlipProbe& probe) {
    video.validate_first_compressed_slot(engine,mappings,probe.handle,probe.slot);
    const auto& group = *video.registration(probe.handle);
    if (!root.resources.empty() || !root.vertex.words.empty() || !root.fragment.words.empty())
        throw gpu::Error{"invalid_indexed_inventory",probe.flip};
    if (!mappings.gpu_readable(engine,root.commands.address,root.commands.words.size()*4))
        throw gpu::Error{"unowned_dcb_range",0};
    validate_agc_submission(engine,root,descriptor);
    const auto pins = video.pins();
    for (const auto& step : probe.suffix) {
        if (step.kind != SyncStep::release) continue;
        auto overlaps = [&](uint64_t base, uint64_t bytes) {
            return step.address >= base ? step.address-base < bytes : base-step.address < 8;
        };
        if (overlaps(root.commands.address,root.commands.words.size()*4) ||
            (descriptor && overlaps(descriptor,16)) ||
            std::ranges::any_of(pins,[&](const auto& pin) { return overlaps(pin.address,pin.size); }) ||
            mappings.gpu_alias_overlaps(step.address,8) || !mappings.gpu_writable(engine,step.address,8))
            throw gpu::Error{"invalid_indexed_display_release",step.offset};
    }
    auto frame = root;
    ScopedResourceState fresh;
    resource_detail::IndexedProvenance proof{descriptor,mappings.generation(),{}};
    auto draws = probe.draws, grids = probe.dispatches;
    uint64_t keys = 0;
    proof.inspect_work = [&](size_t at, const ScopedResourceRegisters& state) {
        auto verify = [&](uint32_t reg) {
            auto lo = state.sh.find(reg), hi = state.sh.find(reg+1);
            if (lo == state.sh.end() || hi == state.sh.end() ||
                !shaders.verified_program(engine.memory(),{reg,lo->second,reg+1,hi->second},owned))
                throw gpu::Error{"unverified_indexed_display_program",at};
        };
        if (!grids.empty() && at == grids.front()) {
            if (grids.size() == 1) {
                // Never let an inherited eight- or twelve-user layout direct
                // descriptor reads from the nine-user post-draw bank.
                const auto control = state.sh.find(0x213);
                if (control == state.sh.end() || ((control->second >> 1) & 31) != 9)
                    throw gpu::Error{"invalid_indexed_display_bank",at};
                for (uint32_t reg = 0x204; reg <= 0x209; ++reg) {
                    const auto it = state.sh.find(reg);
                    const bool nonzero = it != state.sh.end() && it->second;
                    if (nonzero != (reg >= 0x207))
                        throw gpu::Error{"invalid_indexed_display_grid",at};
                }
            }
            verify(0x20c);
            grids = grids.subspan(1);
            return;
        }
        if (draws.empty() || at != draws.front())
            throw gpu::Error{"mismatched_indexed_display_work",at};
        const auto plane = check_flip_attachment(group,probe.slot,state,at);
        if ((keys && keys != plane.address) || mappings.gpu_alias_overlaps(plane.address,plane.bytes) ||
            !mappings.gpu_readable(engine,plane.address,plane.bytes) ||
            !mappings.gpu_writable(engine,plane.address,plane.bytes))
            throw gpu::Error{"unverified_indexed_draw_metadata",at};
        if (!keys) {
            for (const auto& step : probe.suffix)
                if (step.kind == SyncStep::release && step.address >= plane.address &&
                    step.address-plane.address < plane.bytes)
                    throw gpu::Error{"invalid_indexed_display_release",step.offset};
        }
        keys = plane.address;
        verify(0xc8);
        verify(8);
        draws = draws.subspan(1);
    };
    resource_detail::Snapshotter scan(engine,mappings,frame,shaders,fresh,nullptr,&proof,owned);
    scan.independent_dependencies(vm).require_complete();
    if (!draws.empty() || !grids.empty() || proof.generation != mappings.generation())
        throw gpu::Error{"incomplete_indexed_display_inventory",probe.flip};
}
}
