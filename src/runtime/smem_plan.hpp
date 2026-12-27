#pragma once
#include "runtime/smem_contract.hpp"
#include <memory>
#include <span>

namespace ps5::runtime::smem {
// First pass includes only direct reads from incoming SGPR pointers.
Plan roots(const gpu::SubmissionCapture& capture, const gpu::FrameCommands& frame);

// Synchronous planning over a validated capture. Nothing borrowed escapes.
struct ProgramCopies { std::size_t avoided{}, bytes{}, site_hits{}, site_work{}; };
Plan plan_borrowed(const gpu::SubmissionCapture&, const gpu::FrameCommands&,
                   bool direct_only, ProgramCopies&, bool reuse_scratch = false);

// One synchronous submission owns the immutable registration inventory.
// No references to the second capture or current draw survive a call.
struct SiteTable;
class ProgramSites {
    const gpu::SubmissionCapture registered;
    std::unique_ptr<SiteTable> sites;
public:
    explicit ProgramSites(gpu::SubmissionCapture);
    ~ProgramSites();
    Plan roots(const gpu::FrameCommands&, ProgramCopies&, bool reuse_scratch = false);
    Plan ranges(const gpu::SubmissionCapture&, const gpu::FrameCommands&, ProgramCopies&,
                bool reuse_scratch = false);
};

// Entry is a word index into the full registered allocation.
Plan plan_program(std::span<const gpu::Word> code, std::size_t entry,
                  std::span<const gpu::Word> users);
}
