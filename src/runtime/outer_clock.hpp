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
    enum class Kind { regular, checked, scalar, dynamic };
    using Tick = unsigned long long;
    struct Boundaries {
        Tick enter{}, leave{}, ret_enter{}, ret_leave{}, retry{}, dispatch_rest{};
        Tick to_scalar{}, to_dynamic{}, to_handler{}, from_handler{}, resume{}, other_rest{};
        Tick checked{}, fast{}, fast_ns{};
    };
    struct Row {
        std::array<Tick, count> elapsed{}, visits{};
        Tick prefix{}, retries{};
        bool valid{true};
        Boundaries boundaries;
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

    bool detail{}, checked{}, upper{};
    Part prior = other;
    Tick engine_start{};

    bool count_only(Part part) const {
        return upper && (part == dispatch || part == engine);
    }

    // Only classify uninterrupted intervals between observed scope changes.
    // A publication that splits a guard sends both fragments to the remainder.
    void split(Part next, Tick delta, Kind kind) {
        auto& b = row.boundaries;
        if (current == dispatch) {
            if (prior == other && next == engine) (checked ? b.ret_enter : b.enter) += delta;
            else if (prior == engine && next == other) (checked ? b.ret_leave : b.leave) += delta;
            else if (prior == engine && next == engine) b.retry += delta;
            else b.dispatch_rest += delta;
            if (next == engine) engine_start = row.elapsed[engine];
        } else if (current == other) {
            if (prior == dispatch && next == handler) {
                if (kind == Kind::scalar) b.to_scalar += delta;
                else if (kind == Kind::dynamic) b.to_dynamic += delta;
                else b.to_handler += delta;
            } else if (prior == handler && next == dispatch) b.from_handler += delta;
            else if (prior == dispatch && checked && next == dispatch) b.resume += delta;
            else b.other_rest += delta;
        }
        prior = current;
    }

    void change(Part next, Tick now, Kind kind = Kind::regular) {
        if (now < last) row.valid = false;
        else {
            row.elapsed[current] += now - last;
            if (detail) split(next, now - last, kind);
        }
        current = next;
        last = now;
    }

public:
    explicit OuterClock(bool enable, Tick begin, bool boundaries = false, bool upper_only = false)
        : start(begin), last(begin), detail(enable && boundaries), upper(enable && upper_only) {
        if (detail && upper) row.valid = false;
        active = enable ? this : nullptr;
    }
    OuterClock(const OuterClock&) = delete;
    ~OuterClock() { active = previous; }

    class Scope {
        OuterClock* owner = active;
        Part parent{};
    public:
        explicit Scope(Part part, Kind kind = Kind::regular)
            : Scope(part, active && !active->count_only(part) ? ns(Clock::now()) : 0, kind) {}
        Scope(Part part, Tick begin, Kind kind = Kind::regular) {
            if (!owner) return;
            ++owner->row.visits[part];
            // The CPU upper bound charges dispatch and engine to the enclosing
            // runtime interval. Retain counts, without either timestamp.
            if (owner->count_only(part)) {
                if (owner->current != other) owner->row.valid = false;
                if (part == dispatch && kind == Kind::checked) ++owner->row.boundaries.checked;
                owner = nullptr;
                return;
            }
            parent = owner->current;
            owner->change(part, begin, kind);
            if (owner->detail && part == dispatch) {
                if (parent != other) owner->row.valid = false;
                owner->checked = kind == Kind::checked;
                if (owner->checked) ++owner->row.boundaries.checked;
            }
        }
        Scope(const Scope&) = delete;
        void finish(Tick end, bool fast = false) {
            if (!owner) return;
            owner->change(parent, end);
            if (fast && owner->detail) {
                if (!owner->checked || parent != dispatch) owner->row.valid = false;
                ++owner->row.boundaries.fast;
                owner->row.boundaries.fast_ns += owner->row.elapsed[engine] - owner->engine_start;
            }
            owner = nullptr;
        }
        ~Scope() { if (owner) finish(ns(Clock::now())); }
    };

    static unsigned current_return() { return active ? active->sequence + 1 : 0; }
    static bool measuring() { return active != nullptr; }

    static void retry() {
        if (active) ++active->row.retries;
    }

    // Keep the logical RET and continuation quanta aligned with Session::ticks.
    // Both execute inside the existing engine interval. Only the scalar payload
    // moves to its own exclusive handler interval.
    static void compiled_returns(Tick calls) {
        if (!active) return;
        auto& r = active->row;
        r.visits[dispatch] += 2 * calls;
        r.visits[engine] += 2 * calls;
        r.boundaries.checked += calls;
        r.boundaries.fast += calls;
    }

    template<class F, class Args>
    static auto payload(F& invoke, const Args& before, Kind kind = Kind::regular) {
        Scope service(handler, kind);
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
        prior = other;
        start = returned;
        sequence = frame;
        return result;
    }

    static void report(unsigned frame, Tick resume, Tick returned) {
        if (!active) return;
        const auto r = active->close(frame, resume, returned);
        const auto& t = r.elapsed;
        const auto& n = r.visits;
        if (active->upper) {
            std::fprintf(stderr, "ARM_UPPER frame=%u valid=%u prefix_ns=%llu runtime_ns=%llu "
                         "handler_ns=%llu capture_ns=%llu publication_ns=%llu wait_ns=%llu "
                         "calls=%llu quanta=%llu retries=%llu handlers=%llu captures=%llu "
                         "publications=%llu waits=%llu checked=%llu\n",
                         frame, unsigned(r.valid), r.prefix, t[other], t[handler], t[capture],
                         t[publication], t[wait], n[dispatch], n[engine], r.retries, n[handler],
                         n[capture], n[publication], n[wait], r.boundaries.checked);
            return;
        }
        std::fprintf(stderr, "ARM_OUTER frame=%u valid=%u prefix_ns=%llu engine_ns=%llu "
                     "dispatch_ns=%llu handler_ns=%llu capture_ns=%llu publication_ns=%llu "
                     "wait_ns=%llu other_ns=%llu calls=%llu quanta=%llu retries=%llu "
                     "handlers=%llu captures=%llu publications=%llu waits=%llu\n",
                     frame, unsigned(r.valid), r.prefix, t[engine], t[dispatch], t[handler],
                     t[capture], t[publication], t[wait], t[other], n[dispatch], n[engine],
                     r.retries, n[handler], n[capture], n[publication], n[wait]);
        if (!active->detail) return;
        const auto& b = r.boundaries;
        std::fprintf(stderr, "ARM_BOUNDARIES frame=%u enter_ns=%llu leave_ns=%llu ret_enter_ns=%llu "
                     "ret_leave_ns=%llu retry_ns=%llu dispatch_rest_ns=%llu to_scalar_ns=%llu "
                     "to_dynamic_ns=%llu to_handler_ns=%llu from_handler_ns=%llu resume_gap_ns=%llu "
                     "other_rest_ns=%llu checked=%llu fast=%llu fast_ns=%llu\n",
                     frame, b.enter, b.leave, b.ret_enter, b.ret_leave, b.retry, b.dispatch_rest,
                     b.to_scalar, b.to_dynamic, b.to_handler, b.from_handler, b.resume,
                     b.other_rest, b.checked, b.fast, b.fast_ns);
    }
};
}
