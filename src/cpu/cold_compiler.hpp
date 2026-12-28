#pragma once

#include "native_program.hpp"
#include <memory>

namespace ps5::cpu {
class FexMemory;
namespace cold {

// One serialized engine owner. No entry, page or bank escapes its session.
class Compiler {
    struct Impl;
    std::unique_ptr<Impl> impl;
    bool started{};
public:
    Compiler();
    ~Compiler();
    bool active() const;
    void first_guest();
    void checked_attempt();
    // True only for a checked handoff at bank.pc. A normal stop, service,
    // yield, invalid fetch or cancellation stays with the caller.
    bool run(FexMemory&, arm_native::Bank&, uint64_t stop, uint64_t service, uint8_t& cancel);
    void report(uint64_t sequence) const;
};
}
}
