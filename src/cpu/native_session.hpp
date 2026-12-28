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

// Paused owner, before first execution. Prepare under a finite limit and
// report whether a generated program matches the current immutable text.
bool arm_session_active(const Engine&);
bool prepare_arm_session(Engine&, std::chrono::steady_clock::time_point);
}
