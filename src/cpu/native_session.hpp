#pragma once
#include "ps5/cpu.hpp"

namespace ps5::cpu {
// Presence is independent of the requested backend and build capabilities.
bool arm_program_present();
// Single ARM path for complete generated programs. Session admission still
// requires a bounded check of the immutable program and cancellation.
bool arm_runtime_available();
// Standalone synthetic programs and instrumentation may lack owner graphs.
bool arm_diagnostic_build();

// Paused owner before first execution. Check the caller's preparation
// limit and cancellation. Generated owners also match the immutable image.
// A first-touch owner validates each new PC before publishing its leaf.
bool arm_session_active(const Engine&);
bool prepare_arm_session(Engine&, std::chrono::steady_clock::time_point);
// Offer a completed scoped import for the next quantum only. No guest
// state changes until the owner revalidates the live RET and stack slot.
void offer_scoped_return(Engine&, unsigned thread, const Exit&, uint64_t caller);
}
