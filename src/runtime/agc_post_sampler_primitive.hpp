#pragma once

#include "runtime/agc_post_sampler_uc_origin.hpp"

#include <limits>
#include <stdexcept>
#include <vector>

namespace ps5::runtime {
// A post-sampler UC add can return through a different stack depth from the
// ordinary state group. Keep the rebased primitive sequence phase-owned; it is
// never inserted into the global profile or selected by an arbitrary SP.
struct PostSamplerPrimitive {
    std::vector<PlatformCall> calls;
    size_t index{};
    PostSamplerUcPin pin{};
    PostSamplerUcProfile profile{};
    uint64_t update_return{};
    uint64_t generation{};

    bool pending() const { return index < calls.size(); }
    const PlatformCall* current() const { return pending() ? &calls[index] : nullptr; }
    bool selects(size_t expected_index, const cpu::Registers& state, uint64_t trap, uint64_t ret,
                 uint64_t descriptor, uint64_t base, uint64_t current_generation, auto word) const {
        const auto* call = current();
        return call && index == expected_index && generation == current_generation &&
            pin.origin.allocation.descriptor == descriptor && pin.origin.allocation.base == base &&
            trap == call->trap_pc && ret == call->return_pc && state.rsp == call->rsp && call->callers &&
            call->callers->matches(state, word);
    }
    bool origin_matches(const cpu::Registers& state, auto word) const {
        return current() && current()->callers &&
            pin.matches(profile, state, current()->callers->resume, update_return, word);
    }
    bool service_matches(size_t expected_index, Service service) const {
        return current() && index == expected_index && current()->service == service;
    }
    bool expects_context_pending() const { return pending() && index == 3; }
    void advance() {
        if (!pending()) throw std::runtime_error("invalid_post_sampler_primitive_step");
        ++index;
    }

    static PostSamplerPrimitive rebase(const std::vector<PlatformCall>& prototype,
                                       const PostSamplerUcPin& pin,
                                       const PostSamplerUcProfile& profile,
                                       uint64_t actual_add_rsp, uint64_t generation,
                                       uint64_t update_return) {
        if (!generation || pin.origin.allocation.generation != generation || !pin.producer_frame ||
            !pin.intermediary_frame || prototype.size() != 4 || prototype[0].service != Service::interpolant ||
            prototype[1].service != Service::prim || prototype[2].service != Service::cx_copy ||
            prototype[3].service != Service::cx_add || !prototype[0].callers || !prototype[1].callers ||
            !prototype[2].callers || !prototype[3].callers)
            throw std::runtime_error("invalid_post_sampler_primitive_prototype");
        if (actual_add_rsp > UINT64_MAX - 0x1a8 ||
            pin.producer_frame != actual_add_rsp + 0x1a8 ||
            pin.producer_frame > UINT64_MAX - 0x20 ||
            pin.intermediary_frame != pin.producer_frame + 0x20)
            throw std::runtime_error("invalid_post_sampler_primitive_owner");
        const auto positive = actual_add_rsp >= prototype[3].rsp;
        const auto distance = positive ? actual_add_rsp - prototype[3].rsp : prototype[3].rsp - actual_add_rsp;
        if (distance > uint64_t(std::numeric_limits<int64_t>::max()))
            throw std::runtime_error("invalid_post_sampler_primitive_delta");
        const auto delta = positive ? int64_t(distance) : -int64_t(distance);
        const auto shift = [&](uint64_t value) {
            if (delta >= 0) {
                const auto amount = uint64_t(delta);
                if (value > UINT64_MAX - amount) throw std::runtime_error("invalid_post_sampler_primitive_address");
                return value + amount;
            }
            const auto amount = uint64_t(-delta);
            if (value < amount) throw std::runtime_error("invalid_post_sampler_primitive_address");
            return value - amount;
        };
        PostSamplerPrimitive result;
        result.pin = pin;
        result.profile = profile;
        result.update_return = update_return;
        result.generation = generation;
        result.calls.assign(prototype.begin(), prototype.end());
        for (size_t i = 0; i < result.calls.size(); ++i) {
            result.calls[i].rsp = shift(result.calls[i].rsp);
            if (!result.calls[i].callers) throw std::runtime_error("invalid_post_sampler_primitive_callers");
            result.calls[i].callers->rbp = shift(result.calls[i].callers->rbp);
            result.calls[i].callers->parent = shift(result.calls[i].callers->parent);
        }
        if (!profile.intermediary_return || !profile.call_return)
            throw std::runtime_error("invalid_post_sampler_primitive_profile");
        result.calls[0].callers->parent_resume = profile.intermediary_return;
        result.calls[1].callers->parent_resume = profile.call_return;
        result.calls[2].source = shift(result.calls[2].source);
        result.calls[3].source = shift(result.calls[3].source);
        if (result.calls[0].callers->parent != pin.producer_frame ||
            result.calls[1].callers->parent != pin.intermediary_frame ||
            result.calls[2].callers->parent != pin.producer_frame ||
            result.calls[3].callers->parent != pin.producer_frame)
            throw std::runtime_error("invalid_post_sampler_primitive_frames");
        if (!result.calls[0].callers->parent_resume || !result.calls[1].callers->parent_resume)
            throw std::runtime_error("invalid_post_sampler_primitive_resume");
        return result;
    }
};
}
