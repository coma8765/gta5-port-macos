#pragma once
#include "ps5/cpu.hpp"

namespace ps5::cpu {
// Build capability for live launcher defaults. Session admission still
// requires a bounded check of the immutable program and cancellation.
bool arm_runtime_default_available();

// Paused owner, before first execution. Prepare under a finite limit and
// report whether a generated program matches the current immutable text.
bool arm_session_active(const Engine&);
bool prepare_arm_session(Engine&, std::chrono::steady_clock::time_point);
}
