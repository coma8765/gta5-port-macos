#pragma once
#include <array>
#include <cstdint>
#include <ostream>
#include <map>

namespace ps5::runtime {
// Per validation pass. Scheduler slots are private lookup keys. Keep every
// live generation independently of both the import tail and retirement ring.
class WorkerEvidence {
    struct Record {
        uint64_t generation{}, created{}, first_dispatch{}, last_dispatch{}, dispatches{};
        uint64_t first_tick{}, last_tick{}, budgets{}, last_budget{}, parks{}, last_park{};
        uint64_t services{}, last_service{}, service_count{}, resumes{}, last_resume{}, retired{};
        bool restored{}, parked{};
    };
    std::array<Record, 64> history{};
    std::map<unsigned, Record> active; // bounded by ScopedSchedule
    uint64_t event{}, generations{}, finished{};

    uint64_t dispatches{}, budgets{};
    Record& row(unsigned id) { return active.at(id); }
public:
    // Pass-local totals include dispatches of workers that have since retired.
    struct Progress {
        uint64_t generation, dispatches, budgets, worker_dispatches, worker_budgets;
    };
    Progress progress(unsigned id) const {
        const auto& r = active.at(id);
        return {r.generation, dispatches, budgets, r.dispatches, r.budgets};
    }
    void boundary(uint64_t at) { event = at; }
    void start(unsigned id, bool restored = false, bool parked = false) {
        auto& r = active[id];
        r.generation = ++generations;
        r.created = restored ? 0 : event;
        r.restored = restored;
        r.parked = parked;
    }
    void park(unsigned id) {
        auto& r = row(id);
        r.parked = true;
        ++r.parks;
        r.last_park = event;
    }
    void dispatch(unsigned id, unsigned tick, bool budget) {
        auto& r = row(id);
        ++dispatches;
        if (!r.dispatches++) {
            r.first_dispatch = event;
            r.first_tick = tick;
        }
        r.last_dispatch = event;
        r.last_tick = tick;
        if (budget) {
            ++budgets;
            ++r.budgets;
            r.last_budget = event;
        }
    }
    void service(unsigned id, uint64_t completed) {
        auto& r = row(id);
        r.parked = false;
        if (r.last_dispatch != event) {
            ++r.resumes;
            r.last_resume = event;
        } else {
            ++r.services;
            r.last_service = event;
        }
        r.service_count = completed;
    }
    void retire(unsigned id) {
        auto& r = row(id);
        r.retired = event;
        history[finished++ % history.size()] = r;
        active.erase(id);
    }
    void report(std::ostream& out) const {
        const auto dropped = finished > history.size() ? finished - history.size() : 0;
        out << R"(,"worker_retirements_dropped":)" << dropped << R"(,"worker_lifecycle":[)";
        bool comma = false;
        auto write = [&](const Record& r) {
            if (comma) out << ',';
            comma = true;
            out << R"({"generation":)" << r.generation
                << R"(,"origin":")" << (r.restored ? "restored" : r.generation == 1 ? "main" : "created")
                << R"(","state":")" << (r.retired ? "retired" : r.parked ? "parked" : "runnable")
                << R"(","created_event":)" << r.created
                << R"(,"first_dispatch_event":)" << r.first_dispatch << R"(,"first_tick":)" << r.first_tick
                << R"(,"last_dispatch_event":)" << r.last_dispatch << R"(,"last_tick":)" << r.last_tick
                << R"(,"dispatches":)" << r.dispatches << R"(,"budget_exits":)" << r.budgets
                << R"(,"last_budget_event":)" << r.last_budget << R"(,"parks":)" << r.parks
                << R"(,"last_park_event":)" << r.last_park << R"(,"fresh_services":)" << r.services
                << R"(,"last_service_event":)" << r.last_service << R"(,"saved_resumes":)" << r.resumes
                << R"(,"last_resume_event":)" << r.last_resume << R"(,"service_count_before":)" << r.service_count
                << R"(,"retired_event":)" << r.retired << '}';
        };
        for (const auto& [id, r] : active) write(r);
        for (auto i = dropped; i < finished; ++i) write(history[i % history.size()]);
        out << ']';
    }
};
}
