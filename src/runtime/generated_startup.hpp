#pragma once
#include "runtime/native_startup.hpp"
#include "runtime/graphics.hpp"
#include "services/scoped_equeue.hpp"
#include <functional>
#include "ps5/loader.hpp"
#include <set>

namespace ps5::content { struct Tree; }

namespace ps5::runtime {
struct Constructor {
    uint64_t address;
    std::string_view owner;
};

// Resolve loader-owned calls against relocated, file-backed guest code.
// Finalization visits the array in reverse, then DT_FINI.
std::vector<Constructor> startup_constructors(cpu::Engine&, const loader::Plan&,
                                              std::span<const loader::ModuleStartup>, bool finalize = false);

// The owner verifies the call site, reserves the byte following the trap
// and writes RET there. Omission retains stop-before-handler behavior.
struct InitEnv {
    uint64_t trap_pc, return_pc;
};

// Verified CALL continuations and their permitted callback addresses.
// Normal exit is only qualified for generated guests with a return landing.
struct AtexitSite {
    uint64_t trap_pc;
    std::vector<std::pair<uint64_t, uint64_t>> calls;
    uint64_t stop_pc;
    bool normal_exit{};
    uint64_t landing{}, guard{};
    size_t allocation_limit{64};
};

// Entry owns the CALL. Optional reverse-table checkpoints describe the
// indirect CALL instruction and verified target order in the native stub.
struct DtInit {
    uint64_t address, return_pc;
    uint64_t indirect_call{}, text_begin{}, text_end{};
    std::vector<uint64_t> targets;
    std::vector<uint64_t> services;
};

// The startup owner must verify the binding and CALL continuation before
// registering an ABI adapter. The bridge stops at the first matching submit.
struct GraphicsSite {
    uint64_t trap_pc, return_pc;
    const loader::Binding* binding;
    std::function<SubmissionRanges(const cpu::Registers&)> ranges;
};

// The loader plan must outlive the prepared startup and its dispatch.
struct PreparedStartup {
    cpu::Registers entry;
    std::vector<Constructor> constructors;
    uint64_t landing{};
    std::map<uint64_t, const loader::Binding*> targets;
    std::optional<InitEnv> init_env;
    std::optional<AtexitSite> atexit;
    std::optional<DtInit> dt_init;
    std::optional<MainCall> main_call;
    gpu::Origin origin{gpu::Origin::generated};
    std::optional<GraphicsSite> graphics;
    struct SuspendPoint { uint64_t trap_pc, return_pc, thunk; };
    std::optional<SuspendPoint> agc_suspend_point;
    // Eager function slots may feed a registered callback. Keep these
    // distinct from the canonical JUMP_SLOT used for trap reporting.
    std::map<uint64_t, uint64_t> function_slots{};
    std::vector<uint64_t> argument_record; // Prepared argc, argv pointers and null terminator.
    bool secondary_heap_mapped{};
    // Owned by the live launcher. No tree, file token or port crosses sessions.
    const content::Tree* content_tree{}; // Borrowed until dispatch returns.
    std::shared_ptr<services::ScopedEqueue> live_queues;
    std::function<uint32_t(cpu::Engine&, const cpu::Registers&)> shader_half_call;
    std::function<uint64_t(size_t, cpu::Engine&, const cpu::Registers&, uint64_t, uint64_t, bool)> reuse_call;
};

// Apply a checked plan to already mapped modules. The owner must separately
// verify backing storage and ABI for every runtime data provider it admits.
// Only the scoped launcher can certify shared, importer-independent traps.
void relocate(cpu::Engine&, const loader::Plan&, PreparedStartup&,
              std::span<const uint64_t> verified_data = {}, uint64_t tls_resolver = 0,
              const std::set<uint64_t>* scoped_traps = nullptr);

// Generated ELF qualification only. Supply a fresh engine and immutable inputs.
// Discard the engine on failure. No private ABI or service emulation.
using GeneratedImages = NativeDependencies;
PreparedStartup prepare_generated(cpu::Engine&, const loader::Plan&, const GeneratedImages&,
                                  std::span<const std::string> argv);
unsigned start_generated(cpu::Engine&, const GeneratedImages&, std::span<const std::string> argv,
                         std::chrono::steady_clock::time_point deadline);
}
