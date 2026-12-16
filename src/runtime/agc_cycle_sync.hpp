#pragma once
#include "runtime/agc_context_rejection.hpp"
#include "runtime/agc_event.hpp"
#include "runtime/agc_stream_topology.hpp"

namespace ps5::runtime {
// A completed repeat topology group can be followed by an event instead
// of another state update. Only its immediate successor may begin a sync.
class CycleSync {
    const std::vector<PlatformCall>* sites{};
    size_t index{};
    uint64_t parent_return{};
    std::optional<StreamTopology> owner;
public:
    bool active() const { return sites != nullptr; }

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
        ++owner->uc.count; // the topology add preceded the final primitive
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

    void returned() {
        if (++index == sites->size()) *this = {};
    }
};
}
