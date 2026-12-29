#pragma once
#include "ps5/cpu.hpp"
#include <vector>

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
// Paused and admitted automatic owner only. Returns guest FS by CPU slot
// for comparison with the independently restored scheduler identities.
std::vector<uint64_t> checkpoint_native(Engine&, ps5::checkpoint::Archive&);
uint64_t native_reference_paths(const Engine&);
bool native_checkpoint_view(const Engine&, uint64_t address, uint64_t size,
                            unsigned flags, bool gpu_read, bool gpu_write);
bool prepare_arm_session(Engine&, std::chrono::steady_clock::time_point);
// Offer a completed scoped import for the next quantum only. No guest
// state changes until the owner revalidates the live RET and stack slot.
void offer_scoped_return(Engine&, unsigned thread, const Exit&, uint64_t caller);
}
