#pragma once
#include "runtime/smem_contract.hpp"
#include <span>

namespace ps5::runtime::smem {
// First pass includes only direct reads from incoming SGPR pointers.
Plan roots(const gpu::SubmissionCapture& capture, const gpu::FrameCommands& frame);

// Synchronous planning over a validated capture. Nothing borrowed escapes.
struct ProgramCopies { std::size_t avoided{}, bytes{}, registration_hits{}; };
Plan plan_borrowed(const gpu::SubmissionCapture&, const gpu::FrameCommands&,
                   bool direct_only, ProgramCopies&, bool reuse_scratch = false,
                   bool reuse_registrations = false);

// Entry is a word index into the full registered allocation.
Plan plan_program(std::span<const gpu::Word> code, std::size_t entry,
                  std::span<const gpu::Word> users);
}
