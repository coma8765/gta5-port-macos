#pragma once
#include "runtime/agc_context_rejection.hpp"
#include "runtime/agc_event.hpp"
#include "runtime/agc_stream_topology.hpp"

namespace ps5::runtime {
// A completed topology group or compute dispatch can be followed by an
// event. Only its immediate successor may begin a fresh sync.
class CycleSync {
    const std::vector<PlatformCall>* sites{};
    size_t index{};
    uint64_t parent_return{}, upload_sp{};
    static constexpr uint64_t depth = 0x710;
    bool filled{};
    std::optional<StreamTopology> owner;
public:
    bool active() const { return sites != nullptr; }

    // The topology snapshot predates its UC add. Compute has no such
    // increment and hands off the already current counts instead.
    static std::optional<StreamTopology> after_topology(const std::optional<StreamTopology>& prior) {
        if (!prior || prior->phase != StreamTopology::Phase::context || !prior->published_input ||
            prior->pending_input || prior->published_wrapper || prior->uc.count >= prior->uc.capacity) return {};
        auto entry = prior;
        ++entry->uc.count;
        return entry;
    }

    std::optional<StreamTopology> after_dispatch(cpu::Engine& engine, const StreamDispatch& dispatch,
                                                 PixelCursor live) {
        if (!upload_sp || !owner || dispatch.packet != owner->cursor.end ||
            live.table != owner->cursor.table || live.end < dispatch.packet ||
            live.end - dispatch.packet != sizeof(DispatchRestart::Packet) ||
            !dispatch.matches(engine, owner->dcb, owner->base, live.end, live.table, SurfaceSyncCursor{}))
            return {};
        owner->cursor = live;
        upload_sp = 0;
        return std::exchange(owner, {});
    }

    bool starts(const MainCall& main, const std::optional<StreamTopology>& prior,
                uint64_t pc, uint64_t sp) const {
        return prior && prior->phase == StreamTopology::Phase::context && prior->published_input &&
               !prior->pending_input && !prior->published_wrapper &&
               std::ranges::any_of(main.stream_cycle_sync, [&](const auto& group) {
                   return !group.empty() && group.front().return_pc == pc && group.front().rsp == sp;
               });
    }

    bool begin(const MainCall& main, const DtInit& init, const std::optional<StreamTopology>& prior,
               uint64_t pc, const cpu::Registers& args, auto&& word, auto&& read) {
        if (active() || !starts(main, prior, pc, args.rsp) || args.rdi != prior->dcb ||
            args.rsi != 16 || args.rdx) return false;
        const std::vector<PlatformCall>* selected{};
        uint64_t observed{};
        for (const auto& group : main.stream_cycle_sync) {
            if (group.empty()) continue;
            const auto& first = group.front();
            if (first.return_pc != pc || first.rsp != args.rsp || first.output != args.rdi ||
                first.service != Service::event_write || first.source != args.rsi || !first.callers) continue;
            const auto& frame = *first.callers;
            if (args.rbp != frame.rbp || word(frame.rbp) != frame.parent || word(frame.rbp + 8) != frame.resume)
                continue;
            observed = word(frame.parent + 8);
            if (observed != frame.parent_resume && !same_context_helper(init, frame.parent_resume, observed, read))
                continue;
            // Multiple registrations of one identical builder layout are
            // equivalent only when the two returns call the same helper.
            if (selected && selected->front().surface_sync != first.surface_sync) return false;
            selected = &group;
        }
        if (!selected) return false;
        sites = selected;
        parent_return = observed;
        owner = prior;
        return true;
    }

    std::optional<PlatformCall> select(uint64_t pc, uint64_t sp, auto&& word) const {
        if (!active() || index >= sites->size()) return {};
        auto site = (*sites)[index];
        if (site.return_pc != pc || site.rsp != sp) return {};
        const auto& frame = *sites->front().callers;
        if (word(frame.rbp) != frame.parent || word(frame.rbp + 8) != frame.resume ||
            word(frame.parent + 8) != parent_return) return {};
        if (site.service == Service::event_write || (site.service == Service::acquire && !site.source)) {
            if (!site.callers || site.callers->rbp != frame.rbp || site.callers->parent != frame.parent ||
                site.callers->resume != frame.resume) return {};
            site.callers->parent_resume = parent_return;
        }
        return site;
    }

    bool retained(cpu::Engine& engine, const MainCall& main, const NestedSurface* current,
                  uint64_t command, uint64_t base, PixelCursor live, const SurfaceSyncCursor& sync,
                  const RegisterList& cx, const RegisterList& sh, const RegisterList& uc,
                  const PublishedDraws& published, auto&& word) const {
        if (!owner || owner->target != current || owner->dcb != command || owner->base != base ||
            owner->cursor.end != live.end || owner->cursor.table != live.table ||
            !sync.matches(engine, command, base, live.end, live.table)) return false;
        const auto& post = main.stream_restore.context;
        const auto storage = main.nested_surface.storage;
        auto same = [](const RegisterList& expected, const RegisterList& active, const RegisterList& saved) {
            auto matches = [&](const RegisterList& list) {
                return !list.drawn && !list.pending && list.packet == expected.packet &&
                       list.table == expected.table && list.count == expected.count && list.capacity == expected.capacity;
            };
            return expected.packet && expected.table && expected.count <= expected.capacity &&
                   matches(active) && matches(saved);
        };
        return storage == owner->published_input->owner && post.wrapper_matches(storage, word) &&
               post.selected(storage, word) && word(post.state + 8) == owner->published_input->data &&
               same(owner->cx, cx, published.context.list) && same(owner->sh, sh, published.shader.list) &&
               same(owner->uc, uc, published.config.list) && published.lists_retained(engine);
    }

    void returned(uint64_t up) {
        if (++index != sites->size()) return;
        const auto& first = sites->front();
        const auto& last = sites->back();
        // Only a normal flush ending in global acquire can own the upload.
        constexpr uint64_t bytes = 3 * 8 + sizeof(scratch_words) + 2 * 32;
        if (first.surface_sync || first.rsp <= depth || last.service != Service::acquire || last.source ||
            up < owner->cursor.end || up - owner->cursor.end != bytes) {
            *this = {};
            return;
        }
        upload_sp = first.rsp - depth;
        owner->cursor.end = up;
        sites = nullptr;
    }

    // Consume before dispatch. Only a checked fill or compute callback
    // may hand this ownership to the next service.
    std::optional<CycleSync> take_compute() {
        if (!upload_sp) return {};
        return std::exchange(*this, {});
    }

    // Only a bounded stack initialization between the upload and flush
    // frames can preserve this continuation. Normal libc checks still apply.
    bool allow_fill(const PlatformCall& call) {
        const auto end = upload_sp + depth;
        if (!upload_sp || filled || call.service != Service::fill || call.source ||
            call.rsp < upload_sp || call.rsp >= end || call.output < call.rsp + 8 ||
            call.output >= end || !call.length || call.length > end - call.output) return false;
        filled = true;
        return true;
    }

    std::optional<PlatformCall> compute_site(const MainCall& main, Service service,
                                             uint64_t pc, uint64_t sp) const {
        if (!upload_sp || (service != Service::sh_upload && service != Service::compute_list &&
                           service != Service::compute_dispatch)) return {};
        const auto& calls = main.update_calls;
        auto unique = [&](Service kind) -> const PlatformCall* {
            if (std::ranges::count(calls, kind, &PlatformCall::service) != 1) return nullptr;
            return &*std::ranges::find(calls, kind, &PlatformCall::service);
        };
        const auto* upload = unique(Service::sh_upload);
        const auto* site = unique(service);
        const auto offset = service == Service::sh_upload ? 0u : 32u;
        if (!upload || !site || !upload->callers || upload->rsp > UINT64_MAX - 0xe8 ||
            upload->callers->rbp != upload->rsp + 24 || upload->callers->parent != upload->rsp + 0xe8 ||
            site->return_pc != pc || site->output != owner->dcb || sp != upload_sp + offset ||
            site->rsp != upload->rsp + offset || site->parent_return != upload->parent_return ||
            site->source != upload->source || site->length != upload->length) return {};
        auto op = *site;
        op.rsp = sp;
        if (service == Service::sh_upload) {
            op.callers->rbp = sp + 24;
            op.callers->parent = sp + 0xe8;
        }
        return op;
    }

    void advanced(uint64_t up) { owner->cursor.end = up; }
};
}
