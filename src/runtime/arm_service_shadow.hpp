#pragma once
#include "cpu/native_service_text.hpp"
#include "runtime/dynamic_import.hpp"
#include "services/scalar_math.hpp"
#include <array>
#include <bit>
#include <cstdio>
#include <optional>

namespace ps5::runtime {

// Predict only the transition. The sole real handler supplies its result bits.
class ArmServiceShadow {
    using Source = cpu::NativeServiceText;
    Source* source;
    static unsigned width(Service service) {
        switch (service) {
        case Service::scalar_math: case Service::ldexp: return 8;
        case Service::powf: case Service::sinf: case Service::cosf:
        case Service::fmodf: case Service::remainderf: return 4;
        default: return 0; // float_math includes operations with guest writes.
        }
    }

public:
    struct Progress { unsigned ticks, returns, handlers, continuations; };
    struct Counts {
        unsigned long long entered{}, guarded{}, owner_declines{}, charge_declines{}, operand_declines{},
            other_declines{}, eligible{}, pending{}, ret_declines{}, matched{}, matched_pending{}, mismatches{};
    } counts;

    explicit ArmServiceShadow(Source* enabled) : source(enabled) {}

    bool enter(const DynamicImport& import, bool draining, bool traced, unsigned thread, const cpu::Exit& trap) {
        if (!source || !draining || traced || !import.matches || !import.ordinary || !import.scalar ||
            !import.service || !width(*import.service)) return false;
        ++counts.entered;
        source->begin_observation(thread, trap);
        return true;
    }

private:
    struct Prediction {
        Source::Continuation observed{};
        cpu::Registers expected{};
        Progress start{};
        unsigned owner{}, bytes{}, expected_reads{}, reads{};
        uint64_t result{};
        bool written{}, bad{};
    } p;
    bool active{};

    template<class T>
    static uint64_t bits(T value) {
        if constexpr (sizeof(T) == 4) return std::bit_cast<uint32_t>(value);
        else return std::bit_cast<uint64_t>(value);
    }

    template<class T>
    void input(unsigned thread, unsigned index, T value) {
        if (!active) return;
        if (index > 1) { p.bad = true; return; }
        const auto expected = index ? p.observed.xmm1 : p.observed.xmm0;
        p.bad |= p.written || p.owner != thread || (p.reads & (1u << index)) ||
                 p.bytes != sizeof(T) || bits(value) != (sizeof(T) == 4 ? uint32_t(expected) : expected);
        p.reads |= 1u << index;
    }

    template<class T>
    void output(unsigned thread, T value) {
        if (!active) return;
        p.bad |= p.written || p.owner != thread || p.bytes != sizeof(T) ||
                 p.reads != p.expected_reads;
        p.result = bits(value);
        p.written = true;
    }

public:
    // Called only after the normal stack, CALL, live slot, stub, frame and budget checks.
    void guarded(Service service, std::optional<services::MathOp> math, unsigned thread,
                 const cpu::Exit& trap, uint64_t slot, uint64_t ret, Progress start) {
        ++counts.guarded;
        const auto pre = source->observe_service(thread, trap, slot, ret);
        if (!pre.resident) { ++counts.owner_declines; return; }
        if (!pre.charged) { ++counts.charge_declines; return; }
        if (!pre.operands) { ++counts.operand_declines; return; }
        if (!pre.eligible) { ++counts.other_declines; return; }
        ++counts.eligible;
        counts.pending += pre.gpu_pending;
        active = true;
        p = {pre, trap.state, start, thread, width(service)};
        // scalar_args always transfers both float lanes. Double operations
        // read XMM0 alone except for pow, which also reads XMM1.
        p.expected_reads = (p.bytes == 4 || math == services::MathOp::pow) ? 3u : 1u;
        p.bad = (service == Service::scalar_math) != math.has_value() ||
                !p.bytes || !ret || trap.reason != cpu::Reason::service || trap.detail != "int3" ||
                !trap.trap_pc || trap.trap_pc == UINT64_MAX || trap.state.rip != trap.trap_pc + 1 ||
                (trap.state.rsp & 15) != 8 || trap.state.rsp > UINT64_MAX - 8;
        p.expected.rip = ret;
        p.expected.rsp += 8;
    }

    void finish(unsigned thread, const cpu::Exit& stopped, Progress after, bool ok) {
        if (!active) return;
        active = false;
        if (after.returns == p.start.returns) { ++counts.ret_declines; return; }
        using Words = std::array<uint64_t, 12>;
        const bool cpu_ok = source->verify_service(thread, p.observed, stopped, p.result, p.bytes);
        if (p.bad || !p.written || !ok || !cpu_ok || thread != p.owner ||
            after.ticks - p.start.ticks != 1 || after.returns - p.start.returns != 1 ||
            after.handlers - p.start.handlers != 1 || after.continuations - p.start.continuations != 1 ||
            stopped.reason != cpu::Reason::stopped || !stopped.detail.empty() || stopped.trap_pc ||
            stopped.fault_address || std::bit_cast<Words>(stopped.state) != std::bit_cast<Words>(p.expected)) {
            ++counts.mismatches;
            return;
        }
        ++counts.matched;
        counts.matched_pending += p.observed.gpu_pending;
    }

    // Forward every access exactly once. Read only values already transferred by the handler.
    template<class Profile>
    struct Access {
        Profile& profile;
        ArmServiceShadow& shadow;
        auto scalar_args(unsigned thread) {
            const auto pair = profile.scalar_args(thread);
            shadow.input(thread, 0, pair[0]);
            shadow.input(thread, 1, pair[1]);
            return pair;
        }
        double double_arg(unsigned thread, unsigned index = 0) {
            const auto value = profile.double_arg(thread, index);
            shadow.input(thread, index, value);
            return value;
        }
        void set_scalar_result(unsigned thread, float value) {
            shadow.output(thread, value);
            profile.set_scalar_result(thread, value);
        }
        void set_double_result(unsigned thread, double value) {
            shadow.output(thread, value);
            profile.set_double_result(thread, value);
        }
    };

    void frame(unsigned sequence) {
        if (!source) return;
        const auto c = counts;
        counts = {};
        std::fprintf(stderr, "ARM_SERVICE_SHADOW frame=%u entered=%llu guarded=%llu owner_declines=%llu "
                     "charge_declines=%llu operand_declines=%llu other_declines=%llu eligible=%llu "
                     "pending=%llu ret_declines=%llu matched=%llu matched_pending=%llu mismatches=%llu\n",
                     sequence, c.entered, c.guarded, c.owner_declines, c.charge_declines, c.operand_declines,
                     c.other_declines, c.eligible, c.pending, c.ret_declines, c.matched, c.matched_pending,
                     c.mismatches);
    }
};
}
