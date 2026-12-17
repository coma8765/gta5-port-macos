#include "runtime/agc_post_sampler_primitive.hpp"

#include <stdexcept>

using namespace ps5::runtime;

namespace {
std::vector<PlatformCall> prototype() {
    std::vector<PlatformCall> result;
    result.push_back({Service::interpolant, 1, 0x100, 0x2000, 0x2d74368, 0x2d76fc0, 0x2d76fc8, 0x22c70});
    result.back().callers = PlatformCall::Callers{0x2038, 0x21a8, 0x267700, 0x261d9f};
    result.push_back({Service::prim, 2, 0x200, 0x2040, 0x2d74368, 0x2d76fc0, 0x21c8, 0x22ce0});
    result.back().callers = PlatformCall::Callers{0x21a8, 0x21c8, 0x1c85f, 0x261d9f};
    result.push_back({Service::cx_copy, 3, 0x300, 0x2000, 1, 0x2168, 0x267711, 0});
    result.back().callers = PlatformCall::Callers{0x2038, 0x21a8, 0x267711, 0x1c85f};
    result.push_back({Service::cx_add, 4, 0x400, 0x2000, 1, 0x2168, 0x267711, 0x27d00});
    result.back().callers = PlatformCall::Callers{0x2038, 0x21a8, 0x267711, 0x1c85f};
    return result;
}

PostSamplerUcPin pin(uint64_t generation, uint64_t add_rsp) {
    PostSamplerUcPin result;
    result.origin.allocation = {0x2d74368, 0x200000, generation, 0x300000, 0x2d76fc0};
    result.origin.invocation = 0x5000;
    result.origin.source = 0x6000;
    result.origin.layout = 0x7000;
    result.receiver = 0x8000;
    result.target = 0x9000;
    result.producer_frame = add_rsp + 0x1a8;
    result.intermediary_frame = result.producer_frame + 0x20;
    return result;
}
}

int main() {
    const PostSamplerUcProfile profile{1, 2, 0x9000, 0x1c85f, 4, 5, 6, 7, 8};
    auto high = PostSamplerPrimitive::rebase(prototype(), pin(9, 0x2100), profile, 0x2100, 9, 0xdef);
    if (high.calls[0].rsp != 0x2100 || high.calls[1].callers->parent != 0x22c8 ||
        high.calls[2].source != 0x2268 || high.calls[1].callers->parent_resume != profile.call_return)
        return 1;
    high.index = 0;
    ps5::cpu::Registers origin_state{};
    origin_state.rsp = high.calls[0].rsp;
    origin_state.rbp = high.calls[0].callers->rbp;
    const auto original_receiver = high.pin.receiver;
    auto origin_word = [&](uint64_t address) {
        if (address == origin_state.rbp) return high.calls[0].callers->parent;
        if (address == origin_state.rbp + 8) return high.calls[0].callers->resume;
        if (address == high.pin.producer_frame) return high.pin.intermediary_frame;
        if (address == high.pin.producer_frame + 8) return profile.intermediary_return;
        if (address == high.pin.intermediary_frame) return high.pin.origin.invocation;
        if (address == high.pin.intermediary_frame + 8) return profile.call_return;
        if (address == high.pin.origin.invocation + 8) return uint64_t{0xdef};
        if (address == high.pin.origin.invocation - 0x20) return original_receiver;
        return uint64_t{};
    };
    if (!high.origin_matches(origin_state, origin_word)) return 2;
    high.update_return ^= 1;
    if (high.origin_matches(origin_state, origin_word)) return 3;
    high.update_return ^= 1;
    high.pin.receiver ^= 1;
    if (high.origin_matches(origin_state, origin_word)) return 4;
    high.pin.receiver ^= 1;

    auto low = PostSamplerPrimitive::rebase(prototype(), pin(9, 0x1f00), profile, 0x1f00, 9, 0xdef);
    if (low.calls[0].rsp != 0x1f00 || low.calls[2].source != 0x2068) return 2;

    for (size_t i = 0; i < high.calls.size(); ++i) {
        high.index = i;
        ps5::cpu::Registers state{};
        state.rsp = high.calls[i].rsp;
        state.rbp = high.calls[i].callers->rbp;
        auto word = [&](uint64_t address) {
        if (address == high.calls[i].callers->rbp) return high.calls[i].callers->parent;
        if (address == high.calls[i].callers->rbp + 8) return high.calls[i].callers->resume;
        if (address == high.calls[i].callers->parent + 8) return high.calls[i].callers->parent_resume;
        return uint64_t{};
        };
        if (!high.selects(i, state, high.calls[i].trap_pc, high.calls[i].return_pc, 0x2d74368, 0x200000, 9, word)) return 3;
        if (high.expects_context_pending() != (i == 3)) return 8;
        if (high.selects(i, state, high.calls[i].trap_pc, high.calls[i].return_pc + 1, 0x2d74368, 0x200000, 9, word) ||
            high.selects(i, state, high.calls[i].trap_pc, high.calls[i].return_pc, 0x2d74368, 0x200000, 8, word)) return 4;
        const auto service = high.calls[i].service;
        high.calls[i].service = Service::copy;
        if (high.service_matches(i, service)) return 5;
        high.calls[i].service = service;
    }
    high.index = high.calls.size();
    if (high.pending()) return 6;

    bool rejected = false;
    try { PostSamplerPrimitive::rebase(prototype(), pin(8, 0x2100), profile, 0x2100, 9, 0xdef); }
    catch (const std::runtime_error&) { rejected = true; }
    return rejected ? 0 : 7;
}
