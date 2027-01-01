#pragma once
#include "native_program.hpp"
#include "ps5/cpu.hpp"
#include <vector>

namespace ps5::cpu {
// Presence is independent of the requested backend and build capabilities.
bool arm_program_present();
// Single ARM path for complete generated programs. Session admission still
// requires a bounded check of the immutable program and cancellation.
bool arm_runtime_available();
// Includes first-touch and instrumented owners. Image admission is separate.
bool arm_owner_available();

// Paused owner before first execution. Check the caller's preparation
// limit and cancellation. Generated owners also match the immutable image.
// A first-touch owner validates each new PC before publishing its leaf.
bool arm_session_active(const Engine&);
arm_native::CallbackProof native_callback(const Engine&, arm_native::CallbackTarget);
// Paused, range-checked unsigned dword bsearch only. Consume the result
// before the next guest dispatch, after committing the final bridge frame.
std::optional<uint32_t> native_bsearch_flags(const Engine&, unsigned, const Registers&,
                                             uint64_t stub, size_t stub_size, size_t body_size);
void finish_native_bsearch(Engine&, unsigned, uint64_t last, uint32_t flags);
// Paused and admitted automatic owner only. Returns guest FS by CPU slot
// for comparison with the independently restored scheduler identities.
std::vector<uint64_t> checkpoint_native(Engine&, ps5::checkpoint::Archive&);
uint64_t native_reference_paths(const Engine&);
bool native_checkpoint_view(const Engine&, uint64_t address, uint64_t size,
                            unsigned flags, bool gpu_read, bool gpu_write);
// The validated sort has armed another comparison on this same guest slot.
// This is only an execution placement hint. The scheduler still chooses when.
void offer_comparison_resume(Engine&, unsigned thread, const Registers&);
// Offer a completed scoped import for the next quantum only. No guest
// state changes until the owner revalidates the live RET and stack slot.
void offer_scoped_return(Engine&, unsigned thread, const Exit&, uint64_t caller);
}
