#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string_view>

namespace ps5::runtime::live_profile {
enum class Family : uint8_t {
    qsort, bsearch, once, initialize, finalize, thread_entry, thread_exit, json, growth, notification, allocator, count
};

// One pass of the serialized dispatcher. No pointers, guest identities or
// callback arguments in the report. A prepared stub is not an invocation
// until this slot actually gets an engine interval.
class CallbackProfile {
public:
    static constexpr size_t capacity = 65;
    struct SortChecks {
        uint64_t metadata{}, runtime{}, guest{}, decodes{}, verify_ns{};
        uint64_t disabled{}, no_owner{}, stale{}, wrong_image{}, absent{}, wrong_abi{}, unsupported{}, state{};
    };
private:
    static constexpr std::array names{"qsort", "bsearch", "once", "initialize", "finalize",
        "thread_entry", "thread_exit", "json", "growth", "notification", "allocator"};
    static_assert(names.size() == size_t(Family::count));
    struct Totals {
        SortChecks sort;
        uint64_t requests{}, native{}, completed{}, cancelled{}, pending{}, carried{};
        uint64_t prepared{}, guest_requests{}, invocations{}, returns{}, unmatched{}, parks{}, retries{}, nested{};
        uint64_t unverified_key{}, standard_limit{}, fallback_provider{};
        uint64_t entries{}, resumes{}, entry_ns{}, resume_ns{}, slices{}, engine_ns{}, handoffs{};
    };
    using Rows = std::array<Totals, names.size()>;
    Rows startup{}, steady{};
    struct Frame { Family family; bool dispatched, invoked; };
    struct Slot {
        std::array<Frame, 256> stack;
        unsigned depth{};
        bool parked_once{};
    };
    std::array<Slot, capacity> slots{};
    const uint64_t& submissions;
    bool after;
    const bool restored, include_startup;
    uint64_t lost{};
    std::optional<uint64_t> last_handoffs;
    Rows& rows() {
        if (!after && submissions) {
            after = true;
            for (size_t i = 0; i < names.size(); ++i)
                steady[i].carried = steady[i].pending = startup[i].pending;
        }
        return after ? steady : startup;
    }
    void emit(const Rows& phase, const char* name) const {
        for (size_t i = 0; i < names.size(); ++i) {
            const auto& r = phase[i];
            const auto& q = r.sort;
            char handoffs[24] = "na";
            if (last_handoffs) std::snprintf(handoffs, sizeof(handoffs), "%llu", r.handoffs);
            std::fprintf(stderr, "CALLBACK_TOTAL phase=%s family=%s requests=%llu native=%llu completed=%llu"
                " cancelled=%llu pending=%llu carried=%llu prepared=%llu guest_requests=%llu invocations=%llu returns=%llu"
                " unmatched=%llu parks=%llu retries=%llu nested=%llu unverified_key=%llu standard_limit=%llu"
                " fallback_provider=%llu entries=%llu resumes=%llu entry_cpu_ns=%llu resume_cpu_ns=%llu"
                " slices=%llu engine_wall_ns=%llu handoffs=%s"
                " proof_metadata=%llu proof_runtime=%llu proof_guest=%llu decodes=%llu verify_wall_ns=%llu"
                " metadata_off=%llu no_owner=%llu stale=%llu wrong_image=%llu absent=%llu wrong_abi=%llu"
                " unsupported=%llu invalid_state=%llu\n", name, names[i], r.requests, r.native, r.completed,
                r.cancelled, r.pending, r.carried, r.prepared, r.guest_requests, r.invocations, r.returns, r.unmatched,
                r.parks, r.retries, r.nested, r.unverified_key, r.standard_limit, r.fallback_provider,
                r.entries, r.resumes, r.entry_ns, r.resume_ns, r.slices, r.engine_ns, handoffs,
                q.metadata, q.runtime, q.guest, q.decodes, q.verify_ns, q.disabled, q.no_owner, q.stale,
                q.wrong_image, q.absent, q.wrong_abi, q.unsupported, q.state);
        }
    }
public:
    explicit CallbackProfile(const uint64_t& retired, bool load = false)
        : submissions(retired), after(retired != 0), restored(load), include_startup(!after) {}
    static std::unique_ptr<CallbackProfile> open(const uint64_t& retired, bool load) {
        const char* value = std::getenv("PS5_CALLBACK_TIMING");
        if (!value || std::string_view(value) != "1") return {};
        return std::make_unique<CallbackProfile>(retired, load);
    }
    SortChecks& sort_checks() { return rows()[size_t(Family::qsort)].sort; }
    void observe_handoffs(uint64_t initial) { last_handoffs = initial; }
    void dispatch(unsigned id, std::chrono::steady_clock::duration duration, uint64_t handoffs = 0) {
        // Advance on every interval, including other slots and ordinary main code.
        const auto delta = handoffs - last_handoffs.value_or(handoffs);
        if (last_handoffs) last_handoffs = handoffs;
        if (id >= slots.size() || !slots[id].depth) return;
        auto& slot = slots[id];
        auto& frame = slot.stack[slot.depth-1];
        auto& r = rows()[size_t(frame.family)];
        if (!frame.dispatched) {
            frame.dispatched = true;
            ++r.invocations;
            if (!frame.invoked) {
                ++r.guest_requests;
                frame.invoked = true;
            }
        }
        ++r.slices;
        r.handoffs += delta;
        r.engine_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
    }
    // An explicit pthread_exit completes the entry without a matching RET.
    void worker_exit(unsigned id, bool returned) {
        auto& r = rows()[size_t(Family::thread_entry)];
        if (id >= slots.size() || slots[id].depth != 1 ||
            slots[id].stack[0].family != Family::thread_entry || !slots[id].stack[0].dispatched) {
            ++r.unmatched;
            return;
        }
        slots[id].depth = 0;
        --r.pending;
        ++r.completed;
        r.returns += returned;
    }
    void cancel() {
        for (auto& r : rows()) {
            r.cancelled += r.pending;
            r.pending = 0;
        }
        for (auto& slot : slots) {
            slot.depth = 0;
            slot.parked_once = false;
        }
    }
    ~CallbackProfile() {
        rows();
        std::fprintf(stderr, "CALLBACK_PROFILE restored=%d steady=%d lost=%llu guest_cpu_ns=na"
                     " blocked_ns=na\n", restored, after, lost);
        if (include_startup) emit(startup, "startup");
        if (after) emit(steady, "steady");
    }
    enum class Route { ordinary, unverified_key, standard_limit, fallback_provider };
    template<class Timer> class Step {
        CallbackProfile* profile;
        unsigned id;
        Family family;
        bool resume;
        uint64_t start;
    public:
        Step(CallbackProfile* p, unsigned slot, Family f, bool continuation = false)
            : profile(p), id(slot), family(f), resume(continuation), start(p ? Timer::now() : 0) {}
        Step(const Step&) = delete;
        void finish(bool done, Route route = Route::ordinary) {
            record(done ? Outcome::done : Outcome::queued, route);
        }
        void park() { record(Outcome::parked); }
        bool completed(bool done) { finish(done); return done; }
        void child(unsigned child) { id = child; finish(false); }
        ~Step() { if (profile) record(Outcome::failed); }
    private:
        enum class Outcome { done, queued, parked, failed };
        // Commit only after the provider has validated the entry or return.
        // A failed resume leaves its frame pending, never a matched return.
        void record(Outcome outcome, Route route = Route::ordinary) {
            if (!profile) return;
            auto& p = *profile;
            profile = nullptr;
            const auto elapsed = Timer::now() - start;
            if (id >= p.slots.size()) { ++p.lost; return; }
            auto& s = p.slots[id];
            auto& r = p.rows()[size_t(family)];
            const bool failed = outcome == Outcome::failed;
            const bool done = outcome == Outcome::done;
            if (resume) {
                ++r.resumes;
                r.resume_ns += elapsed;
                if (failed || !s.depth || s.stack[s.depth-1].family != family ||
                    !s.stack[s.depth-1].dispatched) {
                    ++r.unmatched;
                    return;
                }
                ++r.returns;
                if (done) {
                    --s.depth;
                    --r.pending;
                    ++r.completed;
                } else {
                    s.stack[s.depth-1].dispatched = false;
                    ++r.prepared;
                }
                return;
            }
            ++r.entries;
            r.entry_ns += elapsed;
            if (family == Family::once && s.parked_once) {
                ++r.retries;
                s.parked_once = false;
            } else {
                ++r.requests;
                ++r.pending;
                if (s.depth) ++r.nested;
            }
            if (outcome == Outcome::parked) {
                ++r.parks;
                s.parked_once = true;
                return;
            }
            r.fallback_provider += route == Route::fallback_provider;
            if (failed || done) {
                --r.pending;
                if (failed) ++r.cancelled;
                else ++r.native;
                return;
            }
            if (s.depth == s.stack.size()) { ++p.lost; return; }
            r.unverified_key += route == Route::unverified_key;
            r.standard_limit += route == Route::standard_limit;
            ++r.prepared;
            s.stack[s.depth++] = {family, false, false};
        }
    };
};
}
