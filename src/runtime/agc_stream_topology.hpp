#pragma once
#include "runtime/agc_direct.hpp"
#include "runtime/agc_pixel_frame.hpp"
#include "runtime/agc_builder.hpp"
#include "runtime/agc_stream_uc.hpp"
#include "runtime/agc_topology.hpp"
#include "runtime/agc_rebind.hpp"
#include "runtime/agc_update_guards.hpp"
#include "runtime/agc_surface_append.hpp"

namespace ps5::runtime {
// Each verified return can arm one successor. The UC pair and following
// primitive callbacks share the same live wrapper and list allocation.
struct StreamTopology {
    const NestedSurface* target;
    uint64_t dcb, base;
    PixelCursor cursor;
    RegisterList cx, sh, uc;
    enum class Phase { copy, add, primitive, context, config_copy, config_add, restore_primitive,
                       rebind, pixel_writer, pixel_payload, color_copy, color_add } phase{};
    uint64_t published_wrapper{}, completed_dispatch{};
    struct ContextInput {
        uint64_t owner, parent, data, compute_state{};
        bool operator==(const ContextInput&) const = default;
    };
    std::optional<ContextInput> pending_input{}, published_input{}, compute_input{};

    static constexpr uint32_t pixel_words = PublishedDraws::pixel_words;
    static constexpr size_t pixel_bytes = PublishedDraws::pixel_bytes;
    std::optional<RegisterSnapshot<pixel_bytes>> pixel{};
    uint64_t color_generation{};

    // The lookup publishes a pointer. Only the guest can fill the payload.
    bool payload_returned(PixelCursor live, uint64_t packet) {
        if (phase != Phase::pixel_payload || !compute_input || !completed_dispatch || pixel ||
            !packet || packet != cursor.end || live.table != cursor.table ||
            live.end < packet || live.end - packet != pixel_bytes) return false;
        cursor = live;
        pixel.emplace();
        phase = Phase::config_copy;
        return true;
    }

    // Freeze the guest-written bytes on the next UC copy, never on lookup.
    bool pin_pixel(cpu::Engine& engine) {
        if (!pixel || phase != Phase::config_copy || pixel->source || cursor.end < pixel_bytes) return false;
        const auto packet = cursor.end - pixel_bytes;
        RegisterSnapshot<pixel_bytes> snapshot;
        if (!cursor.owns_payload(engine, dcb, base, packet, pixel_words) || packet < base ||
            !snapshot.pin(engine, packet)) return false;
        const auto words = std::bit_cast<std::array<uint32_t, pixel_words + 2>>(snapshot.bytes);
        if (words[0] != (0xc0007600u | (pixel_words << 16)) || words[1] != 12) return false;
        *pixel = snapshot;
        return true;
    }

    bool writing_pixel() const { return phase == Phase::pixel_writer || phase == Phase::pixel_payload; }
    bool color_append() const { return phase == Phase::color_copy || phase == Phase::color_add; }

    // Only the final checked topology CX add can hand off the retained lists.
    bool begin_color_append(const MainCall& main, const std::vector<PlatformCall>& group,
                            size_t index, uint64_t generation) {
        if (phase != Phase::primitive || !pixel || !pixel->source || !compute_input || !completed_dispatch ||
            &group != &main.stream_topology_prim || group.size() != 4 ||
            index != 3 || group[index].service != Service::cx_add || !generation)
            return false;
        ++cx.count;
        ++uc.count;
        color_generation = generation;
        phase = Phase::color_copy;
        return true;
    }

    bool registered_color_call(const MainCall& main, const PlatformCall& call) const {
        if (!color_append() || call.service != (phase == Phase::color_add ? Service::cx_add : Service::cx_copy) ||
            !call.callers || call.output != SurfaceAppend::pairs || main.nested_surface.sp < 32 ||
            call.rsp != main.nested_surface.sp - 32 || call.rsp > UINT64_MAX - 72 ||
            call.source != call.rsp + 72) return false;
        return std::ranges::count_if(main.update_calls, [&](const PlatformCall& site) {
            return site.service == call.service && site.rsp == call.rsp &&
                   site.return_pc == call.return_pc && site.trap_pc == call.trap_pc &&
                   site.source == call.source && site.output == call.output && site.length == call.length &&
                   site.callers && site.callers->rbp == call.callers->rbp &&
                   site.callers->parent == call.callers->parent && site.callers->resume == call.callers->resume &&
                   site.callers->parent_resume == call.callers->parent_resume;
        }) == 1;
    }

    bool continuing() const {
        return phase == Phase::config_copy || phase == Phase::config_add || phase == Phase::restore_primitive;
    }

    // The second distinct CX publication owns the current helper. Recheck
    // the entire state frame with that verified return on each service.
    bool restore_owner(const MainCall& main, auto&& word) const {
        const auto& pass = main.stream_restore;
        auto post = pass.context;
        if ((!continuing() && phase != Phase::rebind && !writing_pixel()) || !published_input || pending_input || !post.wrapper.resume ||
            !post.resume || pass.state_return != post.resume ||
            published_input->owner != main.nested_surface.storage) return false;
        if (compute_input) {
            const auto& input = *compute_input;
            post.resume = input.parent;
            return completed_dispatch && input.owner == published_input->owner &&
                   post.matches_compute(main.context_return, input.owner, dcb, input.compute_state, word) &&
                   word(post.state + 8) == published_input->data && word(input.compute_state + 8) == input.data;
        }
        post.resume = published_input->parent;
        return post.matches(post.sp, main.context_return, published_input->owner, dcb, word) &&
               word(post.state + 8) == published_input->data;
    }

    uint64_t prior_compute_data() const {
        return phase == Phase::context && completed_dispatch && published_input && (!published_wrapper || compute_input)
            ? published_input->data : 0;
    }

    void require_input(ContextInput input, bool add) {
        if (phase != Phase::context || !input.owner || !input.parent ||
            !input.data || input.data > UINT64_MAX - 8 ||
            (input.compute_state && !prior_compute_data()) ||
            (compute_input && (input.compute_state != compute_input->compute_state ||
                               input.data != compute_input->data || input.owner != compute_input->owner)) ||
            (published_input && (published_input->owner != input.owner ||
                                 (!input.compute_state && published_input->data != input.data))) ||
            (add ? pending_input != input : pending_input.has_value()))
            throw std::runtime_error("invalid_stream_context_data");
        if (!add) pending_input = input;
    }

    // Both topology publications are complete. CX and sync now share
    // the same current counts, including across compute dispatches.
    void primitive_returned() {
        ++uc.count;
        ++cx.count;
        phase = Phase::context;
    }

    // A copy never predicts a second wrapper. Only an observed, distinct
    // registered wrapper can claim the next entry after publication.
    bool context_returned(const PlatformCall& op) {
        if (phase != Phase::context || !pending_input || !op.length || op.length == published_wrapper)
            return false;
        if (op.service == Service::cx_copy) return true;
        if (op.service != Service::cx_add) return false;
        ++cx.count;
        // The two registered wrappers can have distinct helper returns.
        // Keep the original restore and bind each pair to the same slot.
        if (pending_input->compute_state) compute_input = pending_input;
        else {
            completed_dispatch = 0;
            if (published_wrapper) published_input = pending_input;
        }
        if (published_wrapper) phase = Phase::config_copy;
        published_wrapper = op.length;
        pending_input.reset();
        return true;
    }

    // Only the two published slot-seven wrappers can offer this alternative
    // to a config copy. PixelRebind owns the order of the registered calls.
    bool select_rebind(const MainCall& main, const PixelRebind& bind, size_t site) {
        if (pixel || !compute_input || !completed_dispatch || !published_wrapper || pending_input ||
            phase != (bind.pending() ? Phase::rebind : Phase::config_copy) ||
            main.stream_rebind.size() != 7 || site >= main.stream_rebind.size() ||
            main.stream_restore.context.sp < 0x110 ||
            main.stream_rebind.front().rsp != main.stream_restore.context.sp - 0x110) return false;
        const auto& op = main.stream_rebind[site];
        if (!bind.accepts(site, op.service, op.output)) return false;
        phase = Phase::rebind;
        return true;
    }

    // Advance only the list changed by the verified callback. Copy sizes
    // come from the registered shader or the generated interpolant block.
    bool rebind_returned(Service op, const RegisterList& context, const RegisterList& shader) {
        if (phase != Phase::rebind) return false;
        if (op == Service::interpolant) return !cx.pending && !sh.pending;
        const bool pixel = op == Service::cx_copy || op == Service::cx_add;
        if (!pixel && op != Service::sh_copy && op != Service::sh_add) return false;
        auto& prior = pixel ? cx : sh;
        const auto& active = pixel ? context : shader;
        if (active.packet != prior.packet || active.table != prior.table || active.drawn ||
            prior.capacity != active.capacity || active.count > active.capacity ||
            active.pending > active.capacity - active.count) return false;
        if (op == Service::cx_copy || op == Service::sh_copy) {
            if (prior.pending || !active.pending || active.count != prior.count) return false;
        } else if (!prior.pending || active.pending || active.count != prior.count + prior.pending) return false;
        prior = active;
        return true;
    }

    void config_returned(PublishedDraws& published) {
        if (phase == Phase::config_copy) {
            // Only a successful UC copy commits the previously pinned packet.
            if (pixel) {
                const auto input = compute_input.value_or(ContextInput{});
                published.pixels.push_back({dcb, *pixel, input.owner, input.compute_state, input.parent});
            }
            phase = Phase::config_add;
        } else if (phase == Phase::config_add) phase = Phase::restore_primitive;
        else throw std::runtime_error("invalid_stream_context_phase");
    }

    // Re-arm from the actual published counts, carrying only the verified
    // owner across the group boundary. No wrapper is pending in a new cycle.
    StreamTopology next_cycle(const RegisterList& context, const RegisterList& shader,
                              const RegisterList& config) const {
        if (phase != Phase::restore_primitive || bool(compute_input) != bool(pixel) ||
            !published_input || pending_input || (pixel && (!pixel->source || !completed_dispatch)) ||
            context.count != cx.count + 1 || config.count != uc.count + 1 || shader.count != sh.count ||
            context.pending || config.pending || shader.pending)
            throw std::runtime_error("invalid_stream_context_lists");
        StreamTopology next{target, dcb, base, cursor, context, shader, config};
        next.published_input = published_input;
        if (pixel) {
            next.compute_input = compute_input;
            next.completed_dispatch = completed_dispatch;
            next.pixel = pixel;
        }
        return next;
    }

    const std::vector<PlatformCall>* primitive_group(const MainCall& main) const {
        const auto& group = main.stream_topology_prim;
        constexpr std::array order{Service::interpolant, Service::prim, Service::cx_copy, Service::cx_add};
        if (phase != Phase::primitive || main.stream_topology.size() != 2 ||
            !std::ranges::equal(group, order, {}, &PlatformCall::service) ||
            group.front().rsp != main.stream_topology.front().rsp || group.front().output != dcb ||
            group[2].source != group[3].source || group[2].output != 1 || group[3].output != 1)
            return nullptr;
        return &group;
    }

    static const std::vector<PlatformCall>* entry(const MainCall& main, uint64_t sp,
                                                   const std::optional<StreamTopology>& next) {
        if (next && next->phase == Phase::primitive && !main.stream_topology.empty() &&
            main.stream_topology.front().rsp == sp) return next->primitive_group(main);
        return select_primitive_group(main, sp);
    }

    const PlatformCall* select(const MainCall& main, const PlatformCall& ordinary) const {
        const auto& sites = main.stream_topology;
        if ((phase != Phase::copy && phase != Phase::add) || sites.size() != 2 ||
            main.stream_topology_prim.size() != 4 || !main.stream_topology_prim[1].callers ||
            sites[0].service != Service::uc_copy || sites[1].service != Service::uc_add ||
            sites[0].source != sites[1].source || sites[0].rsp != sites[1].rsp) return nullptr;
        const auto& op = sites[phase == Phase::add];
        if (op.service != ordinary.service || op.return_pc != ordinary.return_pc ||
            op.trap_pc != ordinary.trap_pc || op.rsp != ordinary.rsp || op.source != ordinary.source ||
            op.length != ordinary.length || op.options != ordinary.options || op.output != 1 ||
            !op.callers || !ordinary.callers || op.callers->parent_resume == ordinary.callers->parent_resume ||
            op.callers->parent_resume != main.stream_topology_prim[1].callers->resume ||
            select_primitive_group(main, op.rsp) != &main.nested_prim) return nullptr;
        return &op;
    }

    bool matches(cpu::Engine& engine, const MainCall& main, const PlatformCall& op,
                 const NestedSurface* current, uint64_t command, uint64_t bottom, PixelCursor live,
                 const RegisterList& context, const RegisterList& shader, const RegisterList& config,
                 const PublishedDraws& published, auto&& word, const char** reason = nullptr) const {
        auto reject = [&](const char* category) {
            if (reason) *reason = category;
            return false;
        };
        const bool binding = phase == Phase::rebind;
        auto same = [&](const RegisterList& prior, const RegisterList& active, const RegisterList& saved,
                       uint64_t pending) {
            auto retained = [&](const RegisterList& list) {
                return list.packet == prior.packet && list.table == prior.table && list.count == prior.count &&
                       list.capacity == prior.capacity && list.pending == pending && !list.drawn;
            };
            const auto top = base + 4 * 1024 * 1024; // checked by valid_command_buffer
            return prior.packet >= base && prior.packet <= cursor.end &&
                   cursor.end - prior.packet >= sizeof(indirect::Packet) &&
                   prior.table >= cursor.table && prior.table <= top &&
                   prior.count <= prior.capacity && prior.capacity <= (top - prior.table) / sizeof(UcPair) &&
                   (binding ? prior.pending == pending && pending <= prior.capacity - prior.count : !prior.pending) &&
                   !prior.drawn && retained(active) && retained(saved);
        };
        const bool restoring = phase == Phase::restore_primitive;
        const bool primitive = phase == Phase::primitive;
        const bool pair = phase == Phase::context;
        if (primitive && !primitive_group(main)) return false;
        if ((primitive || pair || restoring) && cx.count >= cx.capacity) return reject("invalid_stream_context_capacity");
        auto expected_uc = uc;
        if (primitive || restoring) ++expected_uc.count; // only the verified UC add advanced the list
        if (!target || target != current) return reject("invalid_stream_context_target");
        // Keep the pre-reservation cursor pinned to the last dispatch.
        const bool lookup = phase == Phase::pixel_payload;
        if (command != dcb || bottom != base || !cursor.end || !cursor.table || live.table != cursor.table ||
            (lookup ? !live.owns_payload(engine, dcb, base, cursor.end, pixel_words) :
                      live.end != cursor.end || !valid_command_buffer(engine, dcb, base, cursor.end, false, cursor.table)))
            return reject("invalid_stream_context_buffer");
        const auto pending_cx = binding ? cx.pending : phase == Phase::color_add ? SurfaceAppend::pairs :
                                uint64_t((primitive || pair || restoring) && op.service == Service::cx_add);
        if (!same(cx, context, published.context.list, pending_cx) ||
            !same(sh, shader, published.shader.list, binding ? sh.pending : 0) ||
            !same(expected_uc, config, published.config.list, phase == Phase::add || phase == Phase::config_add) ||
            (!pair && !binding && !writing_pixel() && !color_append() && uc.count >= uc.capacity) ||
            uc.capacity > published.config.bytes.size() / sizeof(UcPair) ||
            uc.table > UINT64_MAX - uc.capacity * sizeof(UcPair) || !published.lists_retained(engine))
            return reject("invalid_stream_context_lists");

        const auto& post = main.stream_restore.context;
        const auto owner = main.nested_surface.storage;
        auto active_pixel = [&] {
            return !main.stream_rebind.empty() && main.stream_rebind.front().source &&
                   word(main.stream_rebind.front().source) == word(dcb + 0xa8);
        };
        const bool committed_pixel = pixel && !continuing();
        auto dispatch_end = cursor.end;
        if (pixel) {
            if (!compute_input || !completed_dispatch || dispatch_end < pixel_bytes ||
                !pixel->matches(engine, dispatch_end - pixel_bytes) || !active_pixel()) return false;
            dispatch_end -= pixel_bytes;
            if (committed_pixel) {
                if (published.pixels.empty()) return false;
                const auto& saved = published.pixels.back();
                if (saved.buffer != dcb || saved.owner != compute_input->owner ||
                    saved.record != compute_input->compute_state || saved.helper_return != compute_input->parent ||
                    saved.snapshot.source != pixel->source || saved.snapshot.bytes != pixel->bytes)
                    return false;
            }
        }
        if (completed_dispatch && (published.cycle_compute || published.completed_cycles.empty() ||
            published.completed_cycles.back().packet != completed_dispatch ||
            dispatch_end < completed_dispatch || dispatch_end - completed_dispatch != sizeof(DispatchRestart::Packet)))
            return reject("invalid_stream_context_dispatch");
        // The registered builder supplies CX bytes. The target encoded by
        // those bytes will be resolved by graphics consumption.
        if (color_append()) return committed_pixel && registered_color_call(main, op);
        if (writing_pixel()) {
            if (!compute_input || post.sp < 64 || !restore_owner(main, word))
                return reject("invalid_stream_pixel_owner");
            if (op.service != (lookup ? Service::payload : Service::pixel_direct) ||
                op.rsp != post.sp - (lookup ? 32 : 64) ||
                (lookup ? op.source != dcb || op.output != op.rsp + 16 : op.output != dcb))
                return reject("invalid_stream_pixel_site");
            if (word(post.sp - 48) != pixel_words) return reject("invalid_stream_pixel_words");
            if (!active_pixel()) return reject("invalid_stream_pixel_active_shader");
            // The post-compute reservation and lookup share the first registered writer.
            if (!valid_pixel_frame(engine, post.sp - 64, main.topology_bias, main.topology_bias + 0x1d434))
                return reject("invalid_stream_pixel_frame");
            return true;
        }
        if (binding) {
            return compute_input && restore_owner(main, word) &&
                   (op.service == Service::cx_add) == bool(cx.pending) &&
                   (op.service == Service::sh_add) == bool(sh.pending) &&
                   std::ranges::any_of(main.stream_rebind, [&](const auto& site) { return &site == &op; });
        }
        if (continuing()) {
            if (!restore_owner(main, word) || post.sp < 0x140 ||
                select_primitive_group(main, post.sp - 0x140) != &main.stream_prim) return false;
            if (restoring) {
                constexpr std::array order{Service::interpolant, Service::prim, Service::cx_copy, Service::cx_add};
                return std::ranges::equal(main.stream_prim, order, {}, &PlatformCall::service) &&
                       std::ranges::any_of(main.stream_prim, [&](const PlatformCall& site) {
                           return site.service == op.service && site.rsp == op.rsp && site.return_pc == op.return_pc;
                       });
            }
            return op.callers && main.stream_prim.front().callers &&
                   op.callers->parent_resume == main.stream_prim.front().callers->parent_resume &&
                   op.service == (phase == Phase::config_copy ? Service::uc_copy : Service::uc_add) &&
                   stream_config_call(op, post.sp, config, published.config.list, uc.count);
        }
        if (pair) {
            if ((op.service != Service::cx_copy && op.service != Service::cx_add) ||
                op.rsp != post.sp || op.output != 1 || !op.callers || op.length == published_wrapper ||
                op.rsp > UINT64_MAX - 0x50 || op.source != op.rsp + 0x50 ||
                main.context_pairs.size() != 2 || !post.wrapper.resume) return false;
            const auto profile = std::ranges::find(main.context_pairs, op.length, &MainCall::ContextPair::wrapper);
            return profile != main.context_pairs.end() && op.callers->resume == profile->wrapper &&
                   op.callers->parent_resume == profile->caller &&
                   std::ranges::count(main.context_pairs, op.length, &MainCall::ContextPair::wrapper) == 1 &&
                   std::ranges::count_if(main.update_calls, [&](const PlatformCall& site) {
                       return site.service == op.service && site.return_pc == op.return_pc &&
                              site.rsp == op.rsp && site.length == op.length;
                   }) == 1;
        }
        const auto& anchor = primitive ? main.stream_topology.front() : op;
        const auto sp = anchor.rsp;
        if (main.stream_topology_prim.size() != 4 || !main.stream_topology_prim[1].callers ||
            !anchor.callers || !sp || sp > UINT64_MAX - 0x2a8 ||
            post.sp != sp + 0x120 || !post.resume || post.resume != main.stream_restore.state_return ||
            post.selector != 0x20 ||
            dcb > UINT64_MAX - 0x41c - 3 || !post.wrapper_matches(owner, word) || !post.selected(owner, word))
            return false;
        if (published_input && (published_input->owner != owner || word(post.state + 8) != published_input->data))
            return false;
        const auto resume = committed_pixel ? compute_input->parent :
                            published_input ? published_input->parent : post.resume;
        if (committed_pixel &&
            (compute_input->owner != owner || !resume ||
             !PostDrawContext::compute_selected(owner, compute_input->compute_state, word) ||
             word(compute_input->compute_state + 8) != compute_input->data)) return false;
        const auto& inner = *main.stream_topology_prim[1].callers;
        if (anchor.callers->parent != inner.rbp || word(inner.rbp) != inner.parent ||
            word(inner.rbp + 8) != inner.resume || word(inner.parent) != post.sp + 0xe8 ||
            word(inner.parent + 8) != inner.parent_resume || word(post.sp + 0xe8) != post.sp + 0x138 ||
            word(post.sp + 0xf0) != resume) return false;
        auto read = [&](uint64_t address, auto& value) {
            return engine.memory().read(address, {reinterpret_cast<uint8_t*>(&value), sizeof(value)}) ==
                   cpu::CopyResult::ok;
        };
        const TopologyState data{sp, dcb, committed_pixel ? 7u : post.selector, false};
        const auto record = committed_pixel ? compute_input->compute_state : post.state;
        uint64_t state{};
        return data.selected(read, owner, data.selector_offset() + 8, record) &&
               data.inputs(read, state) && state == owner && data.mode(read, state) &&
               // After publication, lists_retained owns the UC bytes. The
               // helper may now reuse its temporary source.
               (primitive || valid_uc_pair(engine, main.uc_template, dcb + 0x41c, op.source,
                                           uc.table + uc.count * sizeof(UcPair), phase == Phase::add));
    }
};
}
