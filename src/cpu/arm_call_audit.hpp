#pragma once
#include "arm_private_trace.hpp"

namespace ps5::cpu::call_audit {
// Diagnostic only. The primary owner serializes guest execution, including
// worker handoffs. No file writes from a guest instruction.
inline std::unique_ptr<arm_native::PrivateTrace> trace;
inline constexpr uint64_t boundary_tag = 1ull << 63;
inline constexpr uint64_t reference_tag = 1ull << 62;
inline constexpr uint64_t indirect_tag = 1ull << 61;

inline void boundary(uint64_t frame) {
    if (frame < 1880 || frame > 1940) return;
    if (trace && trace->active()) {
        trace->record(boundary_tag | frame);
        trace->boundary(1);
    }
    trace.reset();
    const auto* path = std::getenv("PS5_ARM_CALL_FILE");
    if (frame == 1940 || !path || !*path) return;
    const auto file = std::string(path) + "." + std::to_string(frame + 1);
    trace = std::make_unique<arm_native::PrivateTrace>(file.c_str(), 1);
    if (trace->active()) trace->record(boundary_tag | frame);
}

inline void entered(uint64_t target, bool indirect) {
    if (trace && trace->active()) trace->record(target | (indirect ? indirect_tag : 0));
}

// Independently account for every reference slice. The reader must prove
// the identity of each charged instruction or reject the entire observation.
inline void reference(uint64_t pc, uint64_t count, uint64_t next = 0, uint8_t opcode = 0) {
    if (!trace || !trace->active()) return;
    trace->record(reference_tag | count);
    trace->record(pc);
    trace->record(next);
    trace->record(opcode);
}
}
