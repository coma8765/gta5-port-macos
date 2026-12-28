#pragma once

#include "native_program.hpp"
#include <memory>

namespace ps5::cpu {
class FexMemory;
namespace arm_native { struct ScalarRun; }
namespace cold {

// Missing sources request a transfer at the unchanged vector PC. Dirty
// destinations supersede the paused image and must never be reread.
struct VectorInputs { uint16_t live{}, request{}; };

struct Links {
    uint64_t owner_runs{}, invocations{}, direct_hits{}, direct_misses{},
             indirect_hits{}, indirect_misses{}, recompiled{}, checked{};
};

// One serialized engine owner. No entry, page or bank escapes its session.
class Compiler {
    struct Impl;
    std::unique_ptr<Impl> impl;
    bool started{};
public:
    // Only the differential fixture constructs an unlinked control.
    explicit Compiler(bool linking = true);
    ~Compiler();
    bool active() const;
    void first_guest();
    void checked_attempt();
    // True only for a checked handoff at bank.pc. A normal stop, service,
    // yield, vector request, invalid fetch or cancellation stays with the caller.
    bool run(FexMemory&, arm_native::Bank&, uint64_t stop, uint64_t service, uint8_t& cancel,
             arm_native::ScalarRun* scalar = nullptr, VectorInputs* vectors = nullptr);
    void report(uint64_t sequence) const;
    const Links& links() const;
};
}
}
