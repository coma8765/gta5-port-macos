#pragma once
#include <chrono>
#include <cstdio>
#include <cstdint>

namespace ps5::cpu {

// The session owner runs the dynamic call synchronously. Other threads and
// work outside the copy body never inherit its attribution.
class ArmCopyTiming {
    using Clock = std::chrono::steady_clock;
    struct Counts {
        unsigned long long bodies{}, scratch{}, list{}, ordinary{}, transfers{}, bytes{}, direct{}, direct_bytes{};
        unsigned long long retirements{}, body_ns{}, transfer_ns{}, retirement_ns{}, nested_ns{};
    };
    Counts counts;
    bool enabled, transferring{}, retiring{};
    static inline thread_local ArmCopyTiming* active{};
    static unsigned long long elapsed(Clock::time_point start) {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count();
    }

public:
    explicit ArmCopyTiming(bool on) : enabled(on) {}
    enum class Path { ordinary, scratch, list };

    class Body {
        ArmCopyTiming* saved = active;
        Clock::time_point start{};
        Path path = Path::ordinary;
    public:
        explicit Body(ArmCopyTiming& study) {
            active = study.enabled && !saved ? &study : nullptr;
            if (active) start = Clock::now();
        }
        Body(const Body&) = delete;
        void resolved(Path value) { path = value; }
        ~Body() {
            if (active) {
                auto& c = active->counts;
                c.body_ns += elapsed(start);
                ++c.bodies;
                if (path == Path::scratch) ++c.scratch;
                else if (path == Path::list) ++c.list;
                else ++c.ordinary;
            }
            active = saved;
        }
    };

    class Transfer {
        ArmCopyTiming* owner{};
        Clock::time_point start{};
        uint64_t length;
    public:
        explicit Transfer(uint64_t n) : length(n) {
            if (!active || active->transferring || active->retiring) return;
            owner = active;
            owner->transferring = true;
            ++owner->counts.transfers;
            owner->counts.bytes += n;
            start = Clock::now();
        }
        Transfer(const Transfer&) = delete;
        void direct() {
            if (owner) {
                ++owner->counts.direct;
                owner->counts.direct_bytes += length;
            }
        }
        ~Transfer() {
            if (!owner) return;
            owner->counts.transfer_ns += elapsed(start);
            owner->transferring = false;
        }
    };

    class Retirement {
        ArmCopyTiming* owner{};
        Clock::time_point start{};
    public:
        Retirement() {
            if (!active || active->retiring) return;
            owner = active;
            owner->retiring = true;
            ++owner->counts.retirements;
            start = Clock::now();
        }
        Retirement(const Retirement&) = delete;
        ~Retirement() {
            if (!owner) return;
            const auto ns = elapsed(start);
            auto& c = owner->counts;
            c.retirement_ns += ns;
            if (owner->transferring) c.nested_ns += ns;
            owner->retiring = false;
        }
    };

    auto take() {
        auto sample = counts;
        counts = {};
        return sample;
    }
    void frame(unsigned sequence) {
        if (!enabled) return;
        const auto c = take();
        std::fprintf(stderr, "ARM_COPY_TIME frame=%u bodies=%llu scratch=%llu list=%llu ordinary=%llu "
                     "transfers=%llu bytes=%llu direct=%llu direct_bytes=%llu retirements=%llu "
                     "body_ns=%llu transfer_ns=%llu retirement_ns=%llu nested_ns=%llu\n",
                     sequence, c.bodies, c.scratch, c.list, c.ordinary, c.transfers, c.bytes,
                     c.direct, c.direct_bytes, c.retirements, c.body_ns, c.transfer_ns, c.retirement_ns, c.nested_ns);
    }
};
}
