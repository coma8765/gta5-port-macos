#pragma once
#include "cpu/native_service_text.hpp"
#include "runtime/dynamic_import.hpp"
#include <cstdio>
#include <optional>

namespace ps5::runtime {

// A bounded observation of the existing dispatch, never a permission to resume.
class ArmServiceProbe {
    cpu::NativeServiceText* source;
    static bool register_math(Service service) {
        // Exclude the general float_math family, which includes output pointers.
        switch (service) {
        case Service::scalar_math: case Service::ldexp: case Service::powf:
        case Service::sinf: case Service::cosf: case Service::fmodf: case Service::remainderf:
            return true;
        default: return false;
        }
    }

public:
    struct Counts {
        unsigned long long calls{}, checked{}, drain{}, owner{}, banks{}, pending{}, math{}, math_pending{};
    } counts;
    bool draining{};

    explicit ArmServiceProbe(cpu::NativeServiceText* enabled) : source(enabled) {}

    std::optional<bool> call(const DynamicImport& import, unsigned thread, bool traced,
                             const unsigned& returns, auto invoke) {
        if (!source) return invoke();
        const bool ordinary = draining && import.matches && import.ordinary;
        // Observe before the handler can publish a fence or change the paused context.
        const auto pre = ordinary ? source->service_snapshot(thread) : cpu::NativeServiceText::Snapshot{};
        const auto initial = returns;
        const auto result = invoke();
        if (!result || !*result) return result;
        ++counts.calls;
        if (returns - initial != 1) return result;
        ++counts.checked;
        if (!ordinary) return result;
        ++counts.drain;
        if (!pre.resident) return result;
        ++counts.owner;
        if (!pre.native) return result;
        ++counts.banks;
        counts.pending += pre.gpu_pending;
        if (!traced && import.scalar && import.service && register_math(*import.service)) {
            ++counts.math;
            counts.math_pending += pre.gpu_pending;
        }
        return result;
    }

    void frame(unsigned seq) {
        if (!source) return;
        const auto row = counts;
        counts = {};
        std::fprintf(stderr, "ARM_SERVICE_PROBE frame=%u calls=%llu checked=%llu drain=%llu "
                     "owner=%llu banks=%llu pending=%llu math=%llu math_pending=%llu\n",
                     seq, row.calls, row.checked, row.drain, row.owner, row.banks, row.pending,
                     row.math, row.math_pending);
    }
};
}
