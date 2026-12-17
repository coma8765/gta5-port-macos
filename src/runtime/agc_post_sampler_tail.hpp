#pragma once

#include "runtime/agc_draw_auto.hpp"
#include "runtime/agc_post_sampler_writer.hpp"
#include "runtime/agc_vertex_copy.hpp"

namespace ps5::runtime {
// The restored stream descriptor is the only qualified source for the first
// tail copy after the owned post-sampler writer.  Keep this transaction
// separate from DirectTail's static layouts until its new frame is consumed.
struct PostSamplerTail {
    enum class Alternative : uint8_t { none, vertex_copy, stream_views };
    PostSamplerUcPin pin{};
    PostSamplerUcProfile profile{};
    RestoredDrawSync restored{};
    uint64_t generation{}, descriptor{}, base{}, cursor{}, tail{}, live_tail{}, source{}, destination{}, writer{}, bias{}, update_return{};
    uint8_t phase{}; // 0=tail copy, 1=descriptor, 2=config copy, 3=config add, 4=draw
    Alternative alternative{Alternative::none};
    VertexDescriptors expected_vertices{};
    bool expected_valid{};
    VertexDescriptors descriptor_vertices{};
    bool descriptor_valid{};
    PlatformCall stream_identity{};
    bool stream_identity_valid{};
    uint64_t descriptor_destination{};
    bool descriptor_effect{}, config_copy_effect{}, config_add_effect{}, published{};
    bool pending{};

    static PostSamplerTail seed(const PostSamplerWriter& owner, const RestoredDrawSync& published,
                                CommandAllocation allocation, uint64_t current_cursor,
                                uint64_t writer_sp, uint64_t bias, auto word) {
        if (!owner.pending() || !allocation.descriptor || !allocation.base || !allocation.generation ||
            allocation.end != owner.reserved_end || current_cursor != allocation.end ||
            allocation.tail != owner.allocation.tail || !published.tail ||
            published.tail != allocation.base + 0x400000 - 0x8a80 ||
            !owner.pin.receiver || !owner.pin.target || !writer_sp || allocation.tail < 512)
            throw std::runtime_error("invalid_post_sampler_tail_seed");
        PostSamplerTail result;
        result.pin = owner.pin;
        result.profile = owner.profile;
        result.restored = published;
        result.generation = allocation.generation;
        result.descriptor = allocation.descriptor;
        result.base = allocation.base;
        result.cursor = current_cursor;
        result.tail = allocation.tail;
        result.source = published.tail;
        result.destination = allocation.tail - 512;
        result.live_tail = result.destination;
        result.writer = writer_sp;
        result.bias = bias;
        result.update_return = owner.update_return;
        if (result.source - result.destination != 640 ||
            !owner.owner_matches(owner.profile, writer_sp, bias, word))
            throw std::runtime_error("invalid_post_sampler_tail_owner");
        result.pending = true;
        return result;
    }

    bool matches(const cpu::Registers& args, uint64_t dcb, uint64_t current_generation,
                 uint64_t current_cursor, uint64_t current_tail, auto word) const {
        return pending && generation == current_generation && descriptor == dcb &&
            current_cursor == cursor && current_tail == live_tail && args.rsp == writer + 64 &&
            args.rbp == args.rsp + 0x28 && args.rdx == 512 && args.rsi == source &&
            args.rdi == destination && word(args.rbp) == writer + 0x98 &&
            word(args.rbp + 8) == bias + 0x24ee9;
    }

    void complete() { pending = false; }
    void tail_returned() { if (!pending || phase != 0) throw std::runtime_error("invalid_post_sampler_tail_phase"); phase = 1; }
    void descriptor_selected(Alternative selected, uint64_t destination) {
        if (!pending || phase != 1 || selected == Alternative::none || !destination)
            throw std::runtime_error("invalid_post_sampler_tail_descriptor");
        alternative = selected;
        descriptor_destination = destination;
    }
    void descriptor_returned() {
        if (!pending || phase != 1 || alternative == Alternative::none || !descriptor_destination ||
            !descriptor_valid)
            throw std::runtime_error("invalid_post_sampler_tail_descriptor_return");
        descriptor_effect = true;
        phase = 2;
    }
    template<class Read>
    bool descriptor_effect_matches(Read read) const {
        VertexDescriptors copied{};
        return expected_valid && descriptor_destination &&
            descriptor_valid && read(descriptor_destination, copied) && copied == descriptor_vertices;
    }
    bool owns(Alternative selected) const {
        return pending && descriptor_effect && alternative == selected;
    }
    template<class Read, class Word>
    bool vertex_config_matches(cpu::Engine& engine, uint64_t template_id, const PlatformCall& call,
                               uint64_t dst, bool add, Read read, Word word) const {
        if (!pending || alternative != Alternative::vertex_copy || !descriptor_effect ||
            call.output != 1 || call.source != call.rsp + 0x50 ||
            !descriptor_effect_matches(read))
            return false;
        std::array<uint8_t, 4> bytes{};
        if (!template_id || engine.memory().read(template_id, bytes) != cpu::CopyResult::ok)
            return false;
        const auto pair = std::bit_cast<uint32_t>(bytes);
        return pair && word(call.source) == pair && (!add || word(dst) == pair);
    }
    template<class Word>
    std::optional<PlatformCall> rebase_config(const PlatformCall& prototype, uint64_t live_rsp,
                                              uint64_t parent_resume, Word word) const {
        if (!pending || phase != 2 || alternative != Alternative::vertex_copy ||
            live_rsp != writer + 0x30 || !prototype.callers || prototype.output != 1 ||
            prototype.source != prototype.rsp + 0x50 || prototype.callers->parent_resume != parent_resume ||
            (prototype.service != Service::uc_copy && prototype.service != Service::uc_add))
            return std::nullopt;
        if (pin.origin.invocation < 0x20 || pin.intermediary_frame > UINT64_MAX - 8 ||
            pin.origin.invocation > UINT64_MAX - 8 ||
            word(live_rsp + 0x38) != live_rsp + 0x68 ||
            word(live_rsp + 0x40) != prototype.length ||
            word(live_rsp + 0x68) != pin.intermediary_frame ||
            word(live_rsp + 0x70) != parent_resume ||
            word(pin.intermediary_frame) != pin.origin.invocation ||
            word(pin.intermediary_frame + 8) != profile.call_return ||
            word(pin.origin.invocation + 8) != update_return ||
            word(pin.origin.invocation - 0x20) != pin.receiver ||
            word(pin.producer_frame) != pin.intermediary_frame)
            return std::nullopt;
        if (live_rsp > UINT64_MAX - 0x68 || writer > UINT64_MAX - 0x98)
            return std::nullopt;
        auto result = prototype;
        result.rsp = live_rsp;
        result.source = live_rsp + 0x50;
        result.callers = PlatformCall::Callers{live_rsp + 0x38, live_rsp + 0x68,
                                               prototype.length, parent_resume};
        return result;
    }
    template<class Range>
    std::optional<PlatformCall> select_config(const Range& calls, Service service, uint64_t return_pc,
                                              uint64_t trap_pc, uint64_t static_rsp, uint64_t live_rsp,
                                              uint64_t parent_resume, auto word) const {
        const PlatformCall* selected = nullptr;
        for (const auto& candidate : calls) {
            if (candidate.service != service || candidate.trap_pc != trap_pc ||
                candidate.return_pc != return_pc || candidate.rsp != static_rsp || candidate.output != 1 ||
                candidate.source != candidate.rsp + 0x50 || !candidate.callers ||
                candidate.callers->parent_resume != parent_resume)
                continue;
            if (selected) return std::nullopt;
            selected = &candidate;
        }
        return selected ? rebase_config(*selected, live_rsp, parent_resume, word) : std::nullopt;
    }
    template<class Word>
    std::optional<PlatformCall> rebase_draw(const PlatformCall& prototype, uint64_t live_rsp,
                                            uint64_t parent_resume, Word word) const {
        if (!pending || phase != 3 || alternative != Alternative::vertex_copy ||
            live_rsp != writer + 0x80 || !prototype.callers ||
            prototype.service != Service::draw_auto || prototype.callers->parent_resume != bias + 0x261d9f)
            return std::nullopt;
        if (pin.origin.invocation < 0x20 || pin.intermediary_frame > UINT64_MAX - 8 ||
            pin.origin.invocation > UINT64_MAX - 8 ||
            word(live_rsp + 0x18) != live_rsp + 0x38 ||
            word(live_rsp + 0x20) != bias + 0x1c895 ||
            word(live_rsp + 0x38) != pin.origin.invocation ||
            word(live_rsp + 0x40) != profile.call_return ||
            word(pin.origin.invocation + 8) != update_return ||
            word(pin.origin.invocation - 0x20) != pin.receiver ||
            word(pin.producer_frame) != pin.intermediary_frame)
            return std::nullopt;
        if (live_rsp > UINT64_MAX - 0x38 || writer > UINT64_MAX - 0x98)
            return std::nullopt;
        auto result = prototype;
        result.rsp = live_rsp;
        result.callers = PlatformCall::Callers{live_rsp + 0x18, live_rsp + 0x38,
                                               bias + 0x1c895, parent_resume};
        return result;
    }
    template<class Range>
    std::optional<PlatformCall> select_draw(const Range& calls, uint64_t return_pc, uint64_t trap_pc,
                                            uint64_t static_rsp, uint64_t live_rsp,
                                            uint64_t parent_resume, auto word) const {
        const PlatformCall* selected = nullptr;
        for (const auto& candidate : calls) {
            if (candidate.service != Service::draw_auto || candidate.trap_pc != trap_pc ||
                candidate.return_pc != return_pc || candidate.rsp != static_rsp || !candidate.callers ||
                candidate.callers->parent_resume != bias + 0x261d9f)
                continue;
            if (selected) return std::nullopt;
            selected = &candidate;
        }
        return selected ? rebase_draw(*selected, live_rsp, parent_resume, word) : std::nullopt;
    }
    template<class Word>
    Alternative select_descriptor(const cpu::Registers& args, const PlatformCall& vertex,
                                  const PlatformCall& stream, uint64_t writer_sp,
                                  uint64_t bias, Word word) const {
        if (!pending || phase != 1 || alternative != Alternative::none || args.rdx != 32 ||
            args.rdi != destination)
            return Alternative::none;
        const bool vertex_match = args.rsp == writer_sp + 0x70 && args.rbp == writer_sp + 0x98 &&
            args.rsi == vertex.source && pin.producer_frame == args.rbp &&
            pin.intermediary_frame == args.rsp + 0x48 &&
            word(args.rbp) == args.rsp + 0x48 && word(args.rbp + 8) == bias + 0x1c87c &&
            word(args.rsp + 0x50) == profile.call_return;
        // The stream alternative has a distinct valid_stream_views frame and
        // outer chain; it is deliberately not claimed by this successor until
        // that complete contract is carried here.
        (void)stream;
        return vertex_match ? Alternative::vertex_copy : Alternative::none;
    }
    bool draw_ready() const {
        return pending && phase == 3 && config_add_effect && !published && alternative != Alternative::none;
    }
    bool permits_config(Service service) const {
        return pending && phase == 2 &&
            ((service == Service::uc_copy && !config_copy_effect) ||
             (service == Service::uc_add && config_copy_effect && !config_add_effect));
    }
    void complete_tail_copy(uint64_t current_generation, uint64_t current_cursor,
                            uint64_t current_tail, const VertexDescriptors& drawn) {
        if (!pending || phase != 0 || generation != current_generation || cursor != current_cursor ||
            live_tail != current_tail)
            throw std::runtime_error("invalid_post_sampler_tail_completion");
        expected_vertices = drawn;
        expected_valid = true;
        tail_returned();
    }
    template<class Read>
    void complete_descriptor(uint64_t current_generation, uint64_t current_cursor,
                             uint64_t current_tail, Read read) {
        if (!pending || phase != 1 || generation != current_generation || cursor != current_cursor ||
            live_tail != current_tail || !descriptor_effect_matches(read))
            throw std::runtime_error("invalid_post_sampler_tail_descriptor_completion");
        descriptor_returned();
    }
    void config_copied() {
        if (!pending || phase != 2 || alternative == Alternative::none || config_copy_effect)
            throw std::runtime_error("invalid_post_sampler_tail_config_copy");
        config_copy_effect = true;
    }
    void config_added() {
        if (!pending || phase != 2 || !config_copy_effect || config_add_effect)
            throw std::runtime_error("invalid_post_sampler_tail_config_add");
        config_add_effect = true;
        phase = 3;
    }
    void published_draw() {
        if (!pending || phase != 3 || !config_add_effect)
            throw std::runtime_error("invalid_post_sampler_tail_publication");
        published = true;
        phase = 4;
    }
};
}
