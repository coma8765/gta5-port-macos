#pragma once
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>

namespace ps5::runtime {
// Owner-thread wall time. Charge only the innermost scope, including when a
// synchronous publication interrupts the engine or a service. No worker timer.
class OuterClock {
public:
    enum Part { other, dispatch, engine, handler, capture, publication, wait, count };
    using Tick = unsigned long long;
    struct Row {
        std::array<Tick, count> elapsed{}, visits{};
        Tick prefix{}, retries{};
        bool valid{true};
    };
    using Clock = std::chrono::steady_clock;
    static Tick ns(Clock::time_point t) {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
    }

private:
    static inline thread_local OuterClock* active{};
    OuterClock* previous = active;
    Part current = other;
    Row row;
    Tick start{}, last{};
    unsigned sequence{};

    void change(Part next, Tick now) {
        if (now < last) row.valid = false;
        else row.elapsed[current] += now - last;
        current = next;
        last = now;
    }

public:
    explicit OuterClock(bool enable, Tick begin) : start(begin), last(begin) {
        active = enable ? this : nullptr;
    }
    OuterClock(const OuterClock&) = delete;
    ~OuterClock() { active = previous; }

    class Scope {
        OuterClock* owner = active;
        Part parent{};
    public:
        explicit Scope(Part part) : Scope(part, active ? ns(Clock::now()) : 0) {}
        Scope(Part part, Tick begin) {
            if (!owner) return;
            parent = owner->current;
            owner->change(part, begin);
            ++owner->row.visits[part];
        }
        Scope(const Scope&) = delete;
        void finish(Tick end) {
            if (!owner) return;
            owner->change(parent, end);
            owner = nullptr;
        }
        ~Scope() { if (owner) finish(ns(Clock::now())); }
    };

    static bool measuring() { return active != nullptr; }

    static void retry() {
        if (active) ++active->row.retries;
    }

    template<class F, class Args>
    static auto payload(F& invoke, const Args& before) {
        Scope service(handler);
        return invoke(before);
    }

    Row close(unsigned frame, Tick resume, Tick returned) {
        // The launch clock predates the live Session on frame one. Preserve
        // the unattributed prefix instead of claiming engine coverage there.
        if (frame != sequence + 1 || current != other || resume > start ||
            (sequence && resume != start)) row.valid = false;
        change(other, returned);
        if (start >= resume) row.prefix = start - resume;
        auto result = row;
        row = {};
        start = returned;
        sequence = frame;
        return result;
    }

    static void report(unsigned frame, Tick resume, Tick returned) {
        if (!active) return;
        const auto r = active->close(frame, resume, returned);
        const auto& t = r.elapsed;
        const auto& n = r.visits;
        std::fprintf(stderr, "ARM_OUTER frame=%u valid=%u prefix_ns=%llu engine_ns=%llu "
                     "dispatch_ns=%llu handler_ns=%llu capture_ns=%llu publication_ns=%llu "
                     "wait_ns=%llu other_ns=%llu calls=%llu quanta=%llu retries=%llu "
                     "handlers=%llu captures=%llu publications=%llu waits=%llu\n",
                     frame, unsigned(r.valid), r.prefix, t[engine], t[dispatch], t[handler],
                     t[capture], t[publication], t[wait], t[other], n[dispatch], n[engine],
                     r.retries, n[handler], n[capture], n[publication], n[wait]);
    }
};
}
