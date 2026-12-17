#pragma once
#include "profile.hpp"
#include "runtime/agc_builder.hpp"

namespace ps5::runtime::live_profile {
inline std::optional<std::pair<const PlatformCall*, const PlatformCall*>> select_post_sampler_uc_metadata(
        const MainCall& main) {
    if (main.target_topology.empty() || main.prim_update.empty()) return {};
    const auto& target = main.target_topology.front();
    const auto& ordinary = main.prim_update.front();
    if (!target.callers || !ordinary.callers) return {};
    const auto parent = target.callers->parent_resume;
    const auto find = [&](Service service) -> const PlatformCall* {
        const auto matches = [&](const PlatformCall& entry) {
            return entry.service == service && entry.rsp == target.rsp && entry.callers &&
                   entry.callers->parent == target.callers->parent &&
                   entry.callers->parent_resume == parent && entry.output == 1;
        };
        const auto it = std::ranges::find_if(main.update_calls, matches);
        return it != main.update_calls.end() && std::ranges::count_if(main.update_calls, matches) == 1
            ? &*it : nullptr;
    };
    const auto* copy = find(Service::uc_copy);
    const auto* add = find(Service::uc_add);
    if (!copy || !add || !copy->callers || !add->callers ||
        copy->source != add->source || copy->length != add->length ||
        copy->callers->resume != add->callers->resume)
        return {};
    return std::pair{copy, add};
}

// Activate the shared imports once per launch. Each caller retains its own
// exact stack locations and both return addresses.
class SyncSites {
    uint64_t bias, dcb;
    uint64_t event, nop, write, release, wait, patch_write, patch_wait, patch_release, acquire;

public:
    SyncSites(uint64_t bias, uint64_t dcb, auto activate) : bias(bias), dcb(dcb) {
        event = activate(Through::launch, 0x2252e48, "aJf+j5yntiU#B#C");
        nop = activate(Through::launch, 0x2253088, "LtTouSCZjHM#B#C");
        write = activate(Through::launch, 0x2252f70, "i1jyy49AjXU#B#C");
        release = activate(Through::launch, 0x2253130, "wr23dPKyWc0#B#C");
        wait = activate(Through::launch, 0x2252f68, "VmW0Tdpy420#B#C");
        patch_write = activate(Through::launch, 0x2252b48, "fPSCdQxgpSw#B#C");
        patch_wait = activate(Through::launch, 0x2252d88, "3KDcnM3lrcU#B#C");
        patch_release = activate(Through::launch, 0x2252be8, "0fWWK5uG9rQ#B#C");
        acquire = activate(Through::launch, 0x2252ea8, "57labkp+rSQ#B#C");
    }

    void append_surfaces(std::vector<PlatformCall>& calls, uint64_t main_sp,
                         const NestedSurface& nested) const {
        const auto event_sp = main_sp - 0x538;
        append(calls, event_sp, event_sp + 0x98, 0x1c945, 0x2621f6, true);
        // The same surface wrapper synchronizes after publishing the
        // register count. Its parent is the frame checked at the copy.
        append(calls, nested.sp + 0x60, nested.sp + 0xf8, 0x1c945, nested.resume - bias, true);
    }

    void append_sampler(std::vector<PlatformCall>& calls, uint64_t main_sp) const {
        // The nested path enters the same sampler wrapper one frame
        // deeper. Its outer continuation differs through global acquire.
        const auto direct = main_sp - 0x588;
        const auto nested = main_sp - 0x5b8;
        append(calls, direct, direct + 0xb8, 0x1a2f0, 0x35fa, true);
        append(calls, nested, nested + 0xb8, 0x1a2f0, 0x1a371, true);
    }

    void register_post_pixel_sync(MainCall& main, std::span<const uint8_t> text, uint64_t owner_extent = 0) const {
        // The later indexed surface bind is reached after stream restore.
        // The pinned image and offline instruction decode establish its
        // distance from that existing profile and its two-byte CALL rax.
        constexpr uint64_t after_restore = 310;
        const auto& restore = main.stream_restore;
        if (main.stream_surface_sync.size() < 3 || restore.state_return < bias ||
            restore.state_return > UINT64_MAX - after_restore || !restore.context.wrapper.resume ||
            !main.nested_surface.sp || main.nested_surface.sp > UINT64_MAX - 0x137)
            throw std::runtime_error("invalid_post_pixel_event_profile");
        const auto resume = restore.state_return + after_restore;
        const auto offset = resume - bias;
        if (offset >= text.size() || text[offset - 2] != 0xff || text[offset - 1] != 0xd0)
            throw std::runtime_error("invalid_post_pixel_surface_call");
        auto calls = main.stream_surface_sync;
        constexpr std::array kinds{16u, 46u};
        for (size_t i = 0; i < kinds.size(); ++i) {
            auto& call = calls[i];
            if (call.service != Service::event_write || call.source != kinds[i] || !call.callers)
                throw std::runtime_error("invalid_post_pixel_event_profile");
            call.callers->parent_resume = resume;
            call.surface_sync = false;
            call.sync_profile = 0;
        }
        auto& global = calls.back();
        if (calls[2].service != Service::scratch || calls[2].length != uint64_t(ScratchOp::nop) ||
            global.service != Service::acquire || global.source || !global.callers)
            throw std::runtime_error("invalid_post_pixel_sync_profile");
        global.callers->parent_resume = resume;
        const auto ordinary_sampler = stream_sequence(StreamStep::sample).profile;
        const auto sampler = ordinary_sampler <= UINT64_MAX - bias
            ? verify_indexed_sampler_site(text, bias, resume, bias + ordinary_sampler, owner_extent)
            : std::nullopt;
        main.post_pixel_surface_sync = PostPixelSurfaceSyncSite{
            std::move(calls), main.nested_surface.sp + 0x128, restore.context.wrapper.resume, sampler};
        main.post_surface_sampler_sync.reset();
        if (sampler) {
            std::vector<PlatformCall> sampler_calls;
            for (auto call : main.update_calls) {
                if (call.sync_profile != ordinary_sampler) continue;
                call.sync_profile = 0;
                sampler_calls.push_back(call);
            }
            if (!sampler_calls.empty())
                main.post_surface_sampler_sync = PostPixelSurfaceSyncSite{std::move(sampler_calls), 0, 0};
        }
    }

    void register_post_sampler_uc(MainCall& main, std::span<const uint8_t> text, uint64_t root_slot) const {
        const auto& surface = main.post_pixel_surface_sync;
        if (!surface || !surface->sampler_successor) return;
        const auto metadata = select_post_sampler_uc_metadata(main);
        if (!metadata) return;
        const auto& ordinary = main.prim_update.front();
        if (!ordinary.callers) return;
        const auto* copy = metadata->first;
        const auto* add = metadata->second;
        const auto parent = main.target_topology.front().callers->parent_resume;
        if (auto proof = verify_post_sampler_uc_profile(text, bias, *surface->sampler_successor, root_slot, dcb,
                parent, ordinary.callers->parent_resume, copy->return_pc, add->return_pc))
            main.post_sampler_uc = PostSamplerUcSites{*proof, *copy, *add,
                                                      copy->callers->resume, add->callers->resume};
    }

    // The event helper is shared. Instantiate the existing caller layouts
    // at the observed depth without adding any ordinary update callbacks.
    void append_cycle(MainCall& main) const {
        const auto sp = main.stream_restore.context.sp;
        if (sp < 0x70 + 0x500 || sp > UINT64_MAX - 0x228 || !main.stream_cycle_sync.empty())
            throw std::runtime_error("invalid_stream_sync_frame");
        const auto event_sp = sp - 0x70;
        for (const auto& site : main.update_calls) {
            if (site.service != Service::event_write || site.source != 16 || !site.callers) continue;
            const auto& frame = *site.callers;
            if (frame.parent <= site.rsp || frame.parent - site.rsp > sp + 0x138 - event_sp ||
                frame.resume <= bias || frame.parent_resume <= bias || site.output != dcb)
                throw std::runtime_error("invalid_stream_sync_layout");
            append(main.stream_cycle_sync.emplace_back(), event_sp, event_sp + (frame.parent - site.rsp),
                   frame.resume - bias, frame.parent_resume - bias, site.surface_sync);
        }
    }

    void append(std::vector<PlatformCall>& calls, uint64_t event_sp, uint64_t parent,
                uint64_t resume, uint64_t parent_resume, bool surface = false,
                uint64_t outer_resume = 0) const {
        const auto first = calls.size();
        const PlatformCall::Callers outer{event_sp + 0x78, parent, bias + resume, bias + parent_resume};
        auto record_event = [&](uint64_t ret, uint64_t type) {
            calls.push_back({Service::event_write, event, bias + ret, event_sp, dcb, type, 0, bias + 0x233b0});
            calls.back().callers = outer;
        };
        record_event(0x327e2, 16);
        record_event(0x329b1, 46);
        if (!surface) record_event(0x329ed, 44);

        const auto builder = event_sp - 8;
        const auto descriptor = builder - 0x468;
        const PlatformCall::Callers inner{builder, outer.rbp, bias + 0x32a03, outer.resume};
        auto scratch = [&](ScratchOp op, uint64_t trap, uint64_t ret, uint64_t depth, uint64_t thunk) {
            calls.push_back({Service::scratch, trap, bias + ret, builder - depth, descriptor,
                             bias + 0x22bb0, uint64_t(op), thunk ? bias + thunk : 0});
            calls.back().parent_return = inner.resume;
        };
        scratch(ScratchOp::nop, nop, 0x32bd5, 0x488, 0x23000);
        scratch(ScratchOp::write, write, 0x32c04, 0x498, 0x23210);
        scratch(ScratchOp::release, release, 0x22fec, 0x4f8, 0);
        scratch(ScratchOp::wait, wait, 0x32c5c, 0x4a8, 0x234b0);

        calls.push_back({Service::scratch_copy, user_trap + 10, bias + 0x230db, builder - 0x4b8, dcb, descriptor});
        calls.back().callers = PlatformCall::Callers{builder - 0x490, builder, bias + 0x32c80, inner.resume};
        auto patch = [&](PatchOp op, uint64_t trap, uint64_t ret, uint64_t thunk) {
            calls.push_back({Service::scratch_patch, trap, bias + ret, builder - 0x488,
                             builder - 0x478, dcb, uint64_t(op), bias + thunk});
            calls.back().callers = inner;
        };
        patch(PatchOp::payload, user_trap + 182, 0x32ca2, 0x27de0);
        patch(PatchOp::write, patch_write, 0x32cbc, 0x27ec0);
        patch(PatchOp::wait, patch_wait, 0x32cc7, 0x27e30);
        patch(PatchOp::release, patch_release, 0x32cd2, 0x27e70);

        calls.push_back({Service::acquire, acquire, bias + 0x32cf8, builder - 0x498, dcb, 1, 0, bias + 0x23190});
        calls.back().callers = inner;
        calls.push_back({Service::acquire, acquire, bias + 0x32aa9, builder - 8, dcb, 0, 0, bias + 0x23190});
        calls.back().callers = outer;
        for (auto i = first; i < calls.size(); ++i) {
            calls[i].surface_sync = surface;
            // Some nested samplers have the same immediate callers. Their
            // outer update return identifies the sequence through acquire.
            calls[i].sync_profile = outer_resume ? outer_resume : parent_resume;
        }
    }
};
}
