#pragma once

#include "native_program.hpp"
#include <memory>
#include <utility>
#include <vector>

namespace ps5::cpu {
class FexMemory;
namespace arm_native { struct ScalarRun; }
namespace cold {
class CheckedProfile;

// Missing sources request a transfer at the unchanged vector PC. Dirty
// destinations supersede the paused image and must never be reread.
struct VectorInputs { uint16_t live{}, request{}; };

struct Links {
    uint64_t owner_runs{}, invocations{}, direct_hits{}, direct_misses{},
             indirect_hits{}, indirect_misses{}, recompiled{}, checked{}, direct_negative_hits{}, direct_service_hits{},
             branch_elided{}, cmp_jcc{}, load_tails{}, tail_instructions{}, load_jcc{}, load_jmp{},
             vector_plans{}, vector_planned{}, vector_runs{}, vector_instructions{},
             vector_splits{}, vector_lazy{}, vector_cuts{}, index_full{}, slab_full{};
};
struct Promotions {
    uint64_t hinted{}, queued{}, coalesced{}, deferred{}, stale{}, declined{}, published{}, invocations{},
             queue_ns{}, cpu_ns{}, publish_ns{}, peak_publish_ns{}, peak_schedule_ns{}, bytes{};
};

// One serialized engine owner. No entry, page or bank escapes its session.
class Compiler {
    struct Impl;
    std::unique_ptr<Impl> impl;
    bool started{};
public:
    // Generated pressure tests can shrink either budget independently.
    struct Limits { size_t entries, bytes; };
    explicit Compiler(Limits limits);
    // Only differential fixtures disable links or promotion.
    explicit Compiler(bool linking = true, bool optimize = true);
    ~Compiler();
    bool active() const;
    const CheckedProfile* checked_profile() const;
    void first_guest();
    void checked_attempt();
    void checked_cost(uint64_t pc, uint64_t next, uint64_t retired, uint64_t ticks);
    void trace_boundary(bool service);
    void checked_snapshot(uint64_t frame, uint64_t (*ns)(uint64_t), bool timed) const;
    void checked_sites(uint64_t (*ns)(uint64_t)) const;
    // True only for a checked handoff at bank.pc. A normal stop, service,
    // yield, vector request, invalid fetch or cancellation stays with the caller.
    bool run(FexMemory&, arm_native::Bank&, uint64_t stop, uint64_t service, uint8_t& cancel,
             arm_native::ScalarRun* scalar = nullptr, VectorInputs* vectors = nullptr);
    void report(uint64_t sequence) const;
    const Links& links() const;
    const Promotions& promotions() const;
    // Hints skip sampling only. Every recipe is derived from live immutable
    // instructions. Only published loops in the requested epoch are exported.
    void hint_register_loop(uint64_t pc, uint32_t size, uint64_t epoch);
    std::vector<std::pair<uint64_t,uint32_t>> completed_register_loops(uint64_t epoch) const;
};
}
}
