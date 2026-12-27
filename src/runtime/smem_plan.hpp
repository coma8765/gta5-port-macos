#pragma once
#include "runtime/smem_contract.hpp"
#include <span>

namespace ps5::runtime::smem {
// First pass includes only direct reads from incoming SGPR pointers.
Plan roots(const gpu::SubmissionCapture& capture, const gpu::FrameCommands& frame);

// Synchronous planning over a validated capture. Nothing borrowed escapes.
struct ProgramCopies { std::size_t avoided{}, bytes{}; };
// Optional counters only. Each call starts with no plans, even when sharing counters.
struct PlanReuse { std::size_t draws{}, hits{}, walked{}, saved{}; };
Plan plan_borrowed(const gpu::SubmissionCapture&, const gpu::FrameCommands&,
                   bool direct_only, ProgramCopies&, bool reuse_scratch = false,
                   PlanReuse* reuse = nullptr);

// Entry is a word index into the full registered allocation.
Plan plan_program(std::span<const gpu::Word> code, std::size_t entry,
                  std::span<const gpu::Word> users);
}
