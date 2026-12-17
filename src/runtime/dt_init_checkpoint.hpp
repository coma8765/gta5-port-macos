#pragma once

#include "runtime/session.hpp"

#include <span>

namespace ps5::runtime {
inline bool accepts_owned_dt_init_stop(cpu::Reason reason, unsigned thread, uint64_t fs, uint64_t rip,
                                       unsigned owner_thread, uint64_t active_fs, uint64_t call_pc) {
    return reason == cpu::Reason::stopped && thread == owner_thread && fs == active_fs && rip == call_pc;
}

template<class Dispatch, class Cancelled, class Exhausted, class Deadline>
bool dt_init_checkpoint(Event& event, bool& pending_boundary, std::span<const Trap> traps, uint64_t ordinary_pc,
                        uint64_t decoder_pc, uint64_t owned_pc, unsigned owner_thread, uint64_t active_fs,
                        Dispatch&& dispatch, Cancelled&& cancelled, Exhausted&& exhausted, Deadline&& deadline) {
    if (!pending_boundary) event = dispatch(true, traps, ordinary_pc);
    pending_boundary = false;
    if (event.exit.reason != cpu::Reason::stopped) return false;
    if (decoder_pc && event.exit.state.rip == decoder_pc) {
        if (exhausted()) event = dispatch(false, {}, 0);
        return false;
    }
    if (owned_pc && accepts_owned_dt_init_stop(event.exit.reason, event.thread, event.exit.state.fs,
                                                event.exit.state.rip, owner_thread, active_fs, owned_pc)) {
        if (cancelled()) {
            event.exit.reason = cpu::Reason::cancelled;
            event.exit.detail = "cancelled";
            return false;
        }
        if (exhausted() || deadline()) event = dispatch(false, {}, 0);
        return false;
    }
    if (event.exit.state.rip != ordinary_pc || event.exit.state.fs != active_fs)
        throw std::runtime_error("invalid_init_checkpoint");
    return true;
}
}
