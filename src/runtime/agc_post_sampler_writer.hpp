#pragma once

#include "runtime/agc_post_sampler_primitive.hpp"

#include <limits>
#include <stdexcept>
#include <array>
#include <bit>

namespace ps5::runtime {
// The target-family writer follows the owned primitive group at a different
// dynamic depth. Keep its three calls private to that transaction.
struct PostSamplerWriter {
    std::vector<PlatformCall> calls;
    size_t index{};
    PostSamplerUcPin pin{};
    PostSamplerUcProfile profile{};
    uint64_t generation{};
    CommandAllocation allocation{};
    uint64_t reserved_end{};
    uint64_t update_return{};

    bool pending() const { return index < calls.size(); }
    const PlatformCall* current() const { return pending() ? &calls[index] : nullptr; }

    bool selects(size_t expected, const cpu::Registers& state, uint64_t trap, uint64_t ret,
                 uint64_t dcb, uint64_t base, uint64_t generation, uint64_t cursor_end,
                 uint64_t cursor_tail, bool cancelled, auto word) const {
        const auto* call = current();
        return call && index == expected && this->generation == generation &&
            allocation.descriptor == dcb && allocation.base == base &&
            !cancelled && allocation.tail == cursor_tail &&
            cursor_end == (index == 0 ? allocation.end : reserved_end) &&
            trap == call->trap_pc && ret == call->return_pc && state.rsp == call->rsp &&
            (!call->callers || call->callers->matches(state, word));
    }

    bool owner_matches(const PostSamplerUcProfile& profile, uint64_t writer_rsp,
                       uint64_t bias, auto word) const {
        const auto& origin = pin.origin;
        return pin.receiver && pin.target == profile.intermediary && update_return &&
            word(pin.intermediary_frame) == origin.invocation &&
            word(pin.intermediary_frame + 8) == profile.call_return &&
            word(origin.invocation + 8) == update_return &&
            word(origin.invocation - 0x20) == pin.receiver &&
            word(pin.producer_frame) == pin.intermediary_frame &&
            word(pin.producer_frame + 8) == bias + 0x1c87c &&
            writer_rsp && writer_rsp <= UINT64_MAX - 0x70 &&
            word(writer_rsp + 0x68) == writer_rsp + 0x98 &&
            word(writer_rsp + 0x70) == bias + 0x24edd;
    }

    void advance() {
        if (!pending()) throw std::runtime_error("invalid_post_sampler_writer_step");
        ++index;
    }

    bool copy_matches(cpu::Engine& engine, const cpu::Registers& r, const PostSamplerUcProfile& profile,
                      uint64_t bias, uint64_t dcb,
                      uint64_t first, uint64_t packet, uint64_t cursor_end, auto word) const {
        if (index != 2 || !first || !packet || packet <= first || packet - first < 56 ||
            packet != allocation.end || cursor_end != reserved_end || r.rsp != calls[2].rsp ||
            r.rbp != r.rsp + 0x48 || r.rdi != packet + 8 ||
            r.rsi != first + 8 || r.rdx != 48 || word(r.rsp + 8) != packet ||
            word(r.rsp + 16) != r.rdi || word(dcb + 16) != packet + 56 ||
            !engine.gpu_readable(first, 56) || !engine.gpu_readable(packet, 56) ||
            !owner_matches(profile, calls[0].rsp, bias, word)) return false;
        std::array<uint8_t, 8> header{};
        constexpr uint64_t expected = (uint64_t{0x8c} << 32) | 0xc00c7600;
        return engine.memory().read(first, header) == cpu::CopyResult::ok &&
            std::bit_cast<uint64_t>(header) == expected &&
            engine.memory().read(packet, header) == cpu::CopyResult::ok &&
            std::bit_cast<uint64_t>(header) == expected &&
            valid_command_buffer(engine, dcb, allocation.base, reserved_end, true, allocation.tail);
    }

    static PostSamplerWriter rebase(const PlatformCall& sh, const PlatformCall& payload,
                                    const PlatformCall& copy, const PostSamplerPrimitive& primitive,
                                    uint64_t static_writer_rsp, CommandAllocation allocation) {
        if (sh.service != Service::sh_direct || payload.service != Service::payload ||
            copy.service != Service::copy || !static_writer_rsp || !allocation.descriptor ||
            primitive.calls.size() != 4 || primitive.pin.origin.allocation.generation != allocation.generation)
            throw std::runtime_error("invalid_post_sampler_writer_prototype");
        if (primitive.calls.front().rsp > UINT64_MAX - 0x110 ||
            allocation.end != primitive.pin.origin.allocation.end ||
            allocation.tail != primitive.pin.origin.allocation.tail)
            throw std::runtime_error("invalid_post_sampler_writer_owner");
        if (static_writer_rsp != sh.rsp || payload.rsp != static_writer_rsp + 32 ||
            static_writer_rsp > UINT64_MAX - 0x110)
            throw std::runtime_error("invalid_post_sampler_writer_delta");
        const auto live_writer_rsp = primitive.calls.front().rsp + 0x110;
        const auto positive = live_writer_rsp >= static_writer_rsp;
        const auto distance = positive ? live_writer_rsp - static_writer_rsp : static_writer_rsp - live_writer_rsp;
        if (distance > uint64_t(std::numeric_limits<int64_t>::max()))
            throw std::runtime_error("invalid_post_sampler_writer_delta");
        const auto delta = positive ? int64_t(distance) : -int64_t(distance);
        const auto shift = [&](uint64_t value) {
            if (delta >= 0) {
                const auto amount = uint64_t(delta);
                if (value > UINT64_MAX - amount) throw std::runtime_error("invalid_post_sampler_writer_address");
                return value + amount;
            }
            const auto amount = uint64_t(-delta);
            if (value < amount) throw std::runtime_error("invalid_post_sampler_writer_address");
            return value - amount;
        };
        PostSamplerWriter result;
        result.pin = primitive.pin;
        result.profile = primitive.profile;
        result.generation = allocation.generation;
        result.allocation = allocation;
        result.update_return = primitive.update_return;
        result.calls = {sh, payload, copy};
        result.calls[0].rsp = shift(sh.rsp);
        result.calls[1].rsp = shift(payload.rsp);
        result.calls[1].output = shift(payload.output);
        result.calls[2].rsp = live_writer_rsp + 32;
        for (auto& call : result.calls) {
            if (call.callers) {
                call.callers->rbp = shift(call.callers->rbp);
                call.callers->parent = shift(call.callers->parent);
            }
        }
        if (result.calls[0].rsp != live_writer_rsp || result.calls[1].rsp != live_writer_rsp + 32 ||
            result.calls[2].rsp != live_writer_rsp + 32 || result.calls[1].output != live_writer_rsp + 48 ||
            result.calls[0].source != sh.source || result.calls[1].source != payload.source ||
            result.calls[0].length != sh.length || result.calls[0].options != sh.options ||
            result.calls[1].length != payload.length || result.calls[1].options != payload.options ||
            result.calls[2].length != 48 || result.calls[2].source || result.calls[2].output)
            throw std::runtime_error("invalid_post_sampler_writer_rebase");
        if (allocation.end > UINT64_MAX - 56)
            throw std::runtime_error("invalid_post_sampler_writer_cursor");
        result.reserved_end = allocation.end + 56;
        return result;
    }
};
}
