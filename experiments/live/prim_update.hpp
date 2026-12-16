#pragma once
#include "profile.hpp"
#include "runtime/native_startup.hpp"

namespace ps5::runtime::live_profile {
enum class PrimitiveCaller { state, topology, target, direct };

// The state and topology helpers copy one UC pair, then publish its count.
inline void append_uc_update(std::vector<PlatformCall>& updates, uint64_t bias, uint64_t uc_sp,
                             uint64_t resume) {
    for (bool add : {false, true}) {
        PlatformCall site{add ? Service::uc_add : Service::uc_copy,
            user_trap + (add ? 176 : 10), bias + (add ? 0x32622 : 0x32612),
            uc_sp, 1, uc_sp + 0x170, bias + 0x2676ae, add ? bias + 0x27d30 : 0};
        site.callers = PlatformCall::Callers{uc_sp + 0x38, uc_sp + 0x1a8,
                                             site.length, resume};
        updates.push_back(site);
    }
}

inline void append_prim_update(std::vector<PlatformCall>& calls, uint64_t bias, uint64_t sp,
                               PrimitiveCaller caller) {
    const auto frame = sp + 0x1a8;
    const auto dcb = bias + 0x2d74368;
    const auto geometry = bias + 0x2d76fc0;
    const bool topology = caller == PrimitiveCaller::topology;
    const bool direct = caller == PrimitiveCaller::direct;
    const bool target = direct || caller == PrimitiveCaller::target;
    const auto resume = bias + (target ? 0x1c85f : topology ? 0x1c839 : 0x1d4b3);
    const auto parent = sp + (target ? 0x1c8 : topology ? 0x1d8 : 0x1f8);
    const auto outer = bias + (direct ? 0x26273c : target ? 0x261d9f : topology ? 0x26165a : 0x261637);

    calls.push_back({Service::interpolant, user_trap + 178, bias + 0x321af, sp,
                     dcb, geometry, bias + 0x2d76fc8, bias + 0x22c70});
    calls.back().callers = PlatformCall::Callers{sp + 0x38, frame, bias + 0x267700, resume};
    calls.push_back({Service::prim, user_trap + 170, bias + 0x267700, sp + 0x40,
                     dcb, geometry, bias + 0x32160, bias + 0x22ce0});
    calls.back().callers = PlatformCall::Callers{frame, parent, resume, outer};

    // The guest appends one stack-resident pair to the existing CX table.
    const PlatformCall::Callers callers{sp + 0x38, frame, bias + 0x267711, resume};
    calls.push_back({Service::cx_copy, user_trap + 10, bias + 0x32372, sp, 1, sp + 0x168, callers.resume});
    calls.back().callers = callers;
    calls.push_back({Service::cx_add, user_trap + 162, bias + 0x32382, sp, 1, sp + 0x168, callers.resume, bias + 0x27d00});
    calls.back().callers = callers;
}

// This pair belongs only to the immediate successor of the wrapped restore.
// Its stack key overlaps nested state, so never add it to update_calls.
inline void stream_topology_sites(MainCall& main, uint64_t bias) {
    const auto sp = main.stream_restore.context.sp;
    if (sp < 0x120 || !main.stream_topology.empty()) throw std::runtime_error("invalid_stream_topology_sites");
    auto& topology = main.stream_topology_prim;
    append_prim_update(topology, bias, sp - 0x120, PrimitiveCaller::topology);
    append_uc_update(main.stream_topology, bias, topology.front().rsp, topology.front().callers->parent_resume);
}
}
