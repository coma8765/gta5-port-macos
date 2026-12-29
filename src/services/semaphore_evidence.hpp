#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <sstream>
#include <string_view>

namespace ps5::services {
// Session-local, outside the checkpoint. Only the private lookup table ever
// sees handles. Loaded objects get fresh ordinals on first observation.
struct SemaphoreEvidence {
    struct State {
        int32_t count = -1;
        unsigned pending{}, ready{}, expired{}, deleted{};
    };
    struct Row {
        uint64_t event{}, services{}, generation{};
        unsigned thread{};
        std::string_view operation, outcome;
        State before, after;
        std::optional<uint32_t> result;
        uint64_t repeats = 1;
    };
    template<size_t N> struct History {
        std::array<Row, N> rows{};
        uint64_t total{};
        void append(const Row& row) { rows[total++ % N] = row; }
        void write(std::ostream& out) const {
            const auto first = total > N ? total - N : 0;
            out << R"({"evicted":)" << first << R"(,"rows":[)";
            for (auto i = first; i < total; ++i) {
                const auto& r = rows[i % N];
                if (i != first) out << ',';
                out << R"({"event":)" << r.event << R"(,"service_count":)" << r.services
                    << R"(,"thread":)" << r.thread << R"(,"generation":)" << r.generation
                    << R"(,"op":")" << r.operation << R"(","outcome":")" << r.outcome
                    << R"(","result":)";
                if (r.result) out << *r.result;
                else out << "null";
                out << R"(,"count_before":)" << r.before.count << R"(,"count_after":)" << r.after.count
                    << R"(,"pending_before":)" << r.before.pending << R"(,"pending_after":)" << r.after.pending
                    << R"(,"woken":)" << (r.after.ready > r.before.ready ? r.after.ready - r.before.ready : 0)
                    << R"(,"ready":)" << r.after.ready << R"(,"expired":)" << r.after.expired
                    << R"(,"deleted":)" << r.after.deleted << R"(,"repeats":)" << r.repeats << '}';
            }
            out << "]}";
        }
    };
    History<32> transitions;
    History<16> busy;
    uint64_t event{}, services{};
    unsigned thread{};

    void report(std::ostream& sink) const {
        if (!transitions.total && !busy.total) return;
        std::ostringstream out;
        out << R"({"type":"semaphore_validation","version":1,"transitions":)";
        transitions.write(out);
        out << R"(,"busy":)";
        busy.write(out);
        out << "}\n";
        sink << out.str();
    }

private:
    struct Identity { uint64_t handle, ordinal; };
    // Keep deleted objects while their saved waits can still return.
    std::array<Identity, 4096 + 65> live{};
    size_t used{};
    std::array<Identity, 32> stale{};
    uint64_t issued{}, removed{};
    bool polling{};

    uint64_t identify(uint64_t handle, bool known, bool retire) {
        auto end = live.begin() + used;
        auto it = std::lower_bound(live.begin(), end, handle,
            [](Identity entry, uint64_t key) { return entry.handle < key; });
        if (it == end || it->handle != handle) {
            if (!known) {
                for (auto entry : stale)
                    if (entry.handle == handle) return entry.ordinal;
                return 0;
            }
            if (used == live.size()) return 0;
            std::move_backward(it, end, end + 1);
            *it = {handle, ++issued};
            ++used;
        }
        const auto ordinal = it->ordinal;
        if (retire) {
            stale[removed++ % stale.size()] = *it;
            std::move(it + 1, live.begin() + used, it);
            --used;
        }
        return ordinal;
    }

    template<class Batch>
    static State state(const Batch& batch, uint64_t handle) {
        State s;
        if (auto it = batch.semas.find(handle); it != batch.semas.end()) s.count = it->second.count;
        for (const auto& w : batch.waits) {
            if (w.handle != handle) continue;
            if (!w.status) ++s.pending;
            else if (!*w.status) ++s.ready;
            else if (*w.status == Batch::expired) ++s.expired;
            else ++s.deleted;
        }
        return s;
    }

public:
    template<class Batch>
    std::optional<uint32_t> observe(const Batch& batch, std::string_view id, const auto& regs, auto invoke) {
        const bool create = id == "188x57JYp0g";
        const bool wait = id == Batch::wait_sema_nid;
        const bool resume = wait && std::ranges::any_of(batch.waits,
            [&](const auto& w) { return w.fs == regs.fs; });
        const auto handle = create ? batch.next : regs.rdi;
        const auto before = create ? State{} : state(batch, handle);
        const auto result = invoke();
        const auto after = state(batch, handle);
        const bool gone = after.count < 0 && !after.ready && !after.expired && !after.deleted;
        const bool known = before.count >= 0 || before.ready || before.expired || before.deleted || !gone;
        const auto generation = identify(handle, known, gone);
        const auto op = create ? "create" : resume ? "resume" : wait ? "wait" :
            id == "4czppHBiriw" ? "signal" : id == "R1Jvn8bSCW8" ? "delete" : "poll";
        const auto outcome = !result ? "parked" : result == Batch::expired ? "timeout" :
            result == Batch::busy ? "busy" : result == Batch::missing ? "missing" :
            result == Batch::base + 13 ? "deleted" : *result ? "error" : resume ? "wake" : "ok";
        Row row{event, services, generation, thread, op, outcome, before, after, result};
        if (result != Batch::busy) {
            polling = false;
            transitions.append(row);
        } else {
            if (polling) {
                auto& last = busy.rows[(busy.total - 1) % busy.rows.size()];
                if (last.thread == thread && last.generation == generation) {
                    row.repeats += last.repeats;
                    last = row;
                    return result;
                }
            }
            polling = true;
            busy.append(row);
        }
        return result;
    }
};
}
