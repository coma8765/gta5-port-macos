#pragma once

#include "profile.hpp"
#include "scoped_cpu_timing.hpp"
#include "runtime/session.hpp"
#include "runtime/direct_service_calls.hpp"
#include "runtime/scoped_reservations.hpp"

namespace ps5::runtime::live_profile {
// One ordinary, fully committed import can nominate repetitions at that
// exact main-image call site for the next dispatch. Never retain guest data.
class ScopedScalarCalls {
    using Helper = cpu::NativeScalarService::Helper;
    DirectServiceCalls calls;
    const Session& session;
    cpu::NativeScalarService::Scoped::Stats stats;
    cpu::NativeScalarService::Scoped scope;
    uint64_t trap{}, slot{}, nonfinite{};
    bool previous_nonfinite{};
    Helper helper{};

    static Helper admit(void* context, uint64_t pc, uint64_t rsp, uint64_t fs,
                        uint64_t ret, uint64_t target, uint64_t plt) {
        const auto& self = *static_cast<const ScopedScalarCalls*>(context);
        if (pc != self.trap || target != self.slot || ret != self.caller ||
            fs != scoped_fs || rsp < top - scoped_stack_size || rsp > top - 8 ||
            !self.calls.compiled(ret, target, plt)) return nullptr;
        return self.helper;
    }

public:
    uint64_t caller{};
    cpu::NativeScalarService request;

    ScopedScalarCalls(cpu::Engine& engine, const Session& session, uint64_t begin, uint64_t end,
                      std::stop_token token, const std::atomic_bool& interrupt)
        : calls(engine, begin, end), session(session),
          scope{interrupt, ScopedCpuTiming::enabled() ? &stats : nullptr}, request{this, admit, token} {
        request.scoped = &scope;
    }
    ~ScopedScalarCalls() {
        if (scope.stats) {
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(stats.provider);
            std::fprintf(stderr, "SCOPED_SCALAR direct=%llu nonfinite=%llu stack=%llu site=%llu "
                         "binding=%llu cancelled=%llu provider_ns=%lld ticks=%u\n",
                         stats.direct, nonfinite, stats.stack, stats.site, stats.binding,
                         stats.cancelled, static_cast<long long>(ns.count()), session.ticks());
        }
    }
    ScopedScalarCalls(const ScopedScalarCalls&) = delete;

    // Stop probing a run of exceptional inputs until the provider sees
    // a finite argument again. Alternating inputs still get a chance.
    bool candidate(bool finite, bool completed) {
        if (!finite) ++nonfinite;
        return !std::exchange(previous_nonfinite, !finite) || finite || completed;
    }

    bool offer(const loader::Binding& binding, uint64_t pc, uint64_t ret, unsigned room) {
        constexpr auto sine = std::ranges::find(adapters, services::sinf_nid, &Adapter::nid);
        constexpr auto cosine = std::ranges::find(adapters, services::cosf_nid, &Adapter::nid);
        if (pc == sine->trap && sine->matches(binding, pc)) helper = services::guest_sinf;
        else if (pc == cosine->trap && cosine->matches(binding, pc)) helper = services::guest_cosf;
        else return false;
        trap = pc;
        slot = binding.target;
        caller = ret;
        request.max_calls = room;
        request.completed = request.pending_ret = 0;
        return true;
    }
};
}
