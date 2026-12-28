#pragma once

#include "cpu/native_service_text.hpp"
#include "runtime/direct_service_calls.hpp"
#include "runtime/dynamic_import.hpp"
#include "runtime/libc_continuation.hpp"
#include "runtime/thread_waits.hpp"
#ifdef PS5_ARM_OUTER_CLOCK
#include "runtime/outer_clock.hpp"
#endif
#include <algorithm>
#include <unordered_map>
#include <vector>

namespace ps5::runtime {
// One prepared main continuation. The owner lends this request only to a
// synchronous quantum inside the ordinary dynamic-service drain.
class NativeScalarCalls {
    using Helper = cpu::NativeScalarService::Helper;
    struct Binding { uint64_t pc, slot; Helper helper; };
    std::vector<Binding> bindings;
    const DirectServiceCalls& calls;
    const LibcContinuation& range;
    uint64_t tls, stack_top;

    template<Helper invoke>
    static float scalar(float value) {
#ifdef PS5_ARM_OUTER_CLOCK
        OuterClock::Scope payload(OuterClock::handler, OuterClock::Kind::scalar);
#endif
        return invoke(value);
    }

    // The CPU checks the live stack word, slot, stub and executable mappings.
    // Match the actual PLT edge against the current immutable caller.
    static Helper admit(void* context, uint64_t pc, uint64_t rsp, uint64_t fs,
                        uint64_t ret, uint64_t slot, uint64_t plt) {
        const auto& self = *static_cast<const NativeScalarCalls*>(context);
        const auto found = std::ranges::find(self.bindings, pc, &Binding::pc);
        if (found == self.bindings.end() || found->slot != slot || fs != self.tls ||
            rsp >= self.stack_top || !dynamic_scalar_frame(self.range, rsp, ret) ||
            !continuation_stack_contains(self.range, rsp, sizeof(ret)) ||
            !self.calls.compiled(ret, slot, plt)) return nullptr;
        return found->helper;
    }

public:
    cpu::NativeServiceText& native;
    cpu::NativeScalarService request;
    unsigned completed{}, pending{};

    NativeScalarCalls(cpu::NativeServiceText& native, const DirectServiceCalls& calls,
                      const LibcContinuation& range, const cpu::Registers& main,
                      std::stop_token cancel, std::span<const Trap> traps,
                      const std::unordered_map<uint64_t, DynamicImport>& imports)
        : calls(calls), range(range), tls(main.fs), stack_top(main.rsp), native(native),
          request{this, admit, cancel} {
        for (const auto& [pc, import] : imports) {
            if (!import.binding || !import.ordinary || !import.matches || !import.scalar || import.operation ||
                (import.service != Service::cosf && import.service != Service::sinf)) continue;
            // Match dispatch's first allowlist entry, including malformed duplicates.
            const auto trap = std::ranges::find(traps, pc, &Trap::pc);
            if (trap == traps.end() || trap->resume_pc != pc + 1) continue;
            bindings.push_back({pc, import.binding->target, import.service == Service::cosf
                ? scalar<services::guest_cosf> : scalar<services::guest_sinf>});
        }
    }
    NativeScalarCalls(const NativeScalarCalls&) = delete;
    bool empty() const { return bindings.empty(); }
};
}
