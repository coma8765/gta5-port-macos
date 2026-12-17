#pragma once

#include "runtime/dt_init_checkpoint.hpp"

#include <stdexcept>
#include <string_view>

// Generated proof of the exact dt_init checkpoint handoff. It does not claim
// full sampler initialization or live MainCall selector coverage.
inline void test_post_sampler_uc_checkpoint() {
    using namespace ps5;
    using namespace ps5::runtime;
    using cpu::Reason;
    constexpr unsigned thread = 7;
    constexpr uint64_t fs = 0x7000, ordinary = 0x5000, owned = 0x6000, decoder = 0x6100;

    if (!accepts_owned_dt_init_stop(Reason::stopped, thread, fs, owned, thread, fs, owned) ||
        accepts_owned_dt_init_stop(Reason::service, thread, fs, owned, thread, fs, owned) ||
        accepts_owned_dt_init_stop(Reason::stopped, thread + 1, fs, owned, thread, fs, owned) ||
        accepts_owned_dt_init_stop(Reason::stopped, thread, fs + 1, owned, thread, fs, owned) ||
        accepts_owned_dt_init_stop(Reason::stopped, thread, fs, owned + 1, thread, fs, owned))
        throw std::runtime_error("owned DT_INIT stop identity drifted");

    auto stopped = [](uint64_t rip, unsigned event_thread = thread, uint64_t event_fs = fs) {
        return Event{event_thread, {Reason::stopped, {.rip = rip, .fs = event_fs}, "stopped"}};
    };
    auto no_cancel = [] { return false; };
    bool pending = false;
    unsigned dispatches = 0;
    Event event = stopped(owned);
    auto dispatch = [&](bool with_stop, std::span<const Trap>, uint64_t pc) {
        ++dispatches;
        if (!with_stop || pc != ordinary) throw std::runtime_error("ordinary dispatch drifted");
        return event;
    };
    if (dt_init_checkpoint(event, pending, {}, ordinary, 0, owned, thread, fs, dispatch,
                           no_cancel, no_cancel, no_cancel) || dispatches != 1 || pending)
        throw std::runtime_error("owned checkpoint was not consumed after dispatch");

    pending = true; dispatches = 0; event = stopped(owned);
    if (dt_init_checkpoint(event, pending, {}, ordinary, 0, owned, thread, fs, dispatch,
                           no_cancel, no_cancel, no_cancel) || dispatches != 0 || pending)
        throw std::runtime_error("pending checkpoint was not reused");

    auto rejects = [&](Event candidate) {
        event = candidate; pending = true;
        try {
            dt_init_checkpoint(event, pending, {}, ordinary, 0, owned, thread, fs, dispatch,
                               no_cancel, no_cancel, no_cancel);
        } catch (const std::runtime_error& error) {
            return std::string_view(error.what()) == "invalid_init_checkpoint";
        }
        return false;
    };
    if (!rejects(stopped(owned, thread + 1)) || !rejects(stopped(owned, thread, fs + 1)) ||
        !rejects(stopped(owned + 1)))
        throw std::runtime_error("unqualified owned checkpoint was accepted");

    bool exhausted = false, followup = false;
    event = stopped(owned); pending = false;
    auto exhaustion_dispatch = [&](bool with_stop, std::span<const Trap>, uint64_t pc) {
        if (with_stop) exhausted = true; else if (!pc) followup = true;
        return with_stop ? event : Event{thread, {Reason::cancelled, {}, "dispatch_limit"}};
    };
    if (dt_init_checkpoint(event, pending, {}, ordinary, 0, owned, thread, fs,
                           exhaustion_dispatch, no_cancel, [&] { return exhausted; }, no_cancel) ||
        !followup || event.exit.reason != Reason::cancelled)
        throw std::runtime_error("owned exhaustion did not terminate");

    bool cancelled = false, cancelled_followup = false;
    event = stopped(owned); pending = false;
    auto cancel_dispatch = [&](bool with_stop, std::span<const Trap>, uint64_t) {
        if (with_stop) cancelled = true; else cancelled_followup = true;
        return event;
    };
    if (dt_init_checkpoint(event, pending, {}, ordinary, 0, owned, thread, fs,
                           cancel_dispatch, [&] { return cancelled; }, no_cancel, no_cancel) ||
        cancelled_followup || event.exit.reason != Reason::cancelled || event.exit.detail != "cancelled")
        throw std::runtime_error("owned cancellation was not terminal");

    bool decoder_exhausted = false, decoder_followup = false;
    event = stopped(decoder); pending = false;
    auto decoder_dispatch = [&](bool with_stop, std::span<const Trap>, uint64_t) {
        if (with_stop) decoder_exhausted = true; else decoder_followup = true;
        return with_stop ? event : Event{thread, {Reason::cancelled, {}, "dispatch_limit"}};
    };
    if (dt_init_checkpoint(event, pending, {}, ordinary, decoder, 0, thread, fs,
                           decoder_dispatch, no_cancel, [&] { return decoder_exhausted; }, no_cancel) ||
        !decoder_followup || event.exit.reason != Reason::cancelled)
        throw std::runtime_error("decoder exhaustion handoff drifted");

    bool deadline = false, deadline_followup = false;
    auto deadline_dispatch = [&](bool with_stop, std::span<const Trap>, uint64_t) {
        if (!with_stop) deadline_followup = true;
        return with_stop ? event : Event{thread, {Reason::cancelled, {}, "deadline"}};
    };
    event = stopped(owned); pending = true;
    if (dt_init_checkpoint(event, pending, {}, ordinary, 0, owned, thread, fs,
                           deadline_dispatch, no_cancel, no_cancel, [&] { return deadline; }) ||
        deadline_followup)
        throw std::runtime_error("deadline fired before deadline");
    deadline = true; event = stopped(owned); pending = true;
    if (dt_init_checkpoint(event, pending, {}, ordinary, 0, owned, thread, fs,
                           deadline_dispatch, no_cancel, no_cancel, [&] { return deadline; }) ||
        !deadline_followup || event.exit.reason != Reason::cancelled)
        throw std::runtime_error("deadline handoff did not terminate");
}
