#pragma once
#include "runtime/smem_contract.hpp"
#include <array>
#include <span>

namespace ps5::runtime::smem {
// First pass includes only direct reads from incoming SGPR pointers.
Plan roots(const gpu::SubmissionCapture& capture, const gpu::FrameCommands& frame);

// The worker receives only owned bytes and values. A successful walk
// describes possible reads, never permission to perform them.
struct DirectInput {
    gpu::Resource code;
    uint64_t entry{}; // Absolute byte address in the registered allocation.
    std::array<gpu::Word, 32> users{};
    gpu::Word count{};
};
struct DirectPlan {
    Plan reads;
    std::size_t work{};
};
DirectPlan plan_direct(const DirectInput&);

// Called on the owner after fresh reduction and registration. Return only
// an exact match for this draw, or nullptr to walk the shader synchronously.
struct DirectCandidates {
    virtual const DirectPlan* find(std::size_t offset, const gpu::Resource& code, uint64_t entry,
                                   std::span<const gpu::Word> users, std::size_t remaining_work,
                                   std::size_t remaining_reads) = 0;
protected:
    ~DirectCandidates() = default;
};

// Synchronous planning over a validated capture. Nothing borrowed escapes.
struct ProgramCopies { std::size_t avoided{}, bytes{}; };
Plan plan_borrowed(const gpu::SubmissionCapture&, const gpu::FrameCommands&,
                   bool direct_only, ProgramCopies&, bool reuse_scratch = false,
                   DirectCandidates* candidates = nullptr);

// Entry is a word index into the full registered allocation.
Plan plan_program(std::span<const gpu::Word> code, std::size_t entry,
                  std::span<const gpu::Word> users);
}
