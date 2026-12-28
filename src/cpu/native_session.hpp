#pragma once
#include "ps5/cpu.hpp"

namespace ps5::cpu {
// Paused owner, before first execution. Prepare under a finite limit and
// report whether a generated program matches the current immutable text.
bool arm_session_active(const Engine&);
bool prepare_arm_session(Engine&, std::chrono::steady_clock::time_point);
}
