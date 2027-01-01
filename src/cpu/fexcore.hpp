#pragma once
#include "native_program.hpp"
#ifdef PS5_ARM_WORKER_SHADOW
#include "native_worker_shadow.hpp"
#endif
#include <cstdint>
#include <memory>
#include <chrono>
#include <unicorn/unicorn.h>

namespace ps5::cpu {
namespace arm_native { struct ScalarRun; }
struct Registers;
struct PreservedGprs;
class FexMemory;
class FexExecutor {
    struct Impl;
    std::unique_ptr<Impl> impl;
public:
    explicit FexExecutor(FexMemory&, bool);
    ~FexExecutor();
    enum class Boundary { fallback, service, stop, budget, cancelled };
    enum class Decline : uint8_t {
        unsupported, unsupported_vex, unsupported_0f, unsupported_lock, code_fetch,
        mutable_code, changed_code, cache_full, single_step, checkpoint, budget, poll,
        memory_read, memory_write, memory_gpu, memory_alignment, fp_mode, fp_input,
        vex_addss, vex_mulss, vex_divss, vex_fma213, vex_move, vex_xorps, profit, count
    };
    enum class Policy : uint8_t { normal, repeat_pc, exit_limit, count };
    struct Run {
        uint64_t pc, remaining, stop, service;
        uint8_t& cancelled;
        std::chrono::steady_clock::time_point deadline;
        bool gpu_pending, primary;
        Decline decline{Decline::unsupported};
        bool profitable_reentry{};
        arm_native::ScalarRun* scalar{};
#ifdef PS5_ARM_NATIVE_HEADER
        uint64_t resumed_service{};
#endif
    };
    void enable_scoped_ss();
    bool enable_lazy_state();
#ifdef PS5_ARM_WORKER_SHADOW
    bool worker_pending() const;
    bool worker_bank(uc_engine*, arm_native::WorkerBank&, arm_native::WorkerShadowStats&) const;
#endif
#ifdef PS5_ARM_SERVICE_PROBE
    bool resident_arm_service() const;
    struct ServiceBank {
        uint64_t gpr[16], lo[16][2], hi[16][2];
        uint16_t dirty;
        bool matches_gprs(const Registers&) const;
        bool operator==(const ServiceBank&) const = default;
    };
    bool service_bank(uint64_t rip, uint64_t epoch, ServiceBank&) const;
#endif
    void materialize(uc_engine*);
    bool pending_preserved_gprs(PreservedGprs&) const;
    void overlay(Registers&, bool committed_ret = false);
    bool write_pending(int reg, uint64_t value);
#ifdef PS5_ARM_NATIVE_HEADER
    arm_native::CallbackProof callback(arm_native::CallbackTarget) const;
    bool arm_direct_memory() const;
    void record_scoped_return();
    bool prepare_arm_session(uint8_t&, std::chrono::steady_clock::time_point);
    struct Controls { uint64_t pc{}; uint32_t flags{}, mxcsr{}; uint64_t tls{}; };
    Boundary run_native(uc_engine*, Run&, Controls&);
    bool read_pending_xmm(int reg, void* value);
    bool write_pending_xmm(int reg, const void* value);
#endif
    Boundary dispatch(uc_engine*, Run&);
#ifdef PS5_ARM_SERVICE_RESUME
    // Private engine handoff. No mappings, values or code pointers are
    // authorized by this word. The normal dispatcher still resolves RIP.
    Boundary dispatch(uc_engine*, Run&, Controls&);
#endif
    bool entry(uint64_t pc);
    void observe_reentry(uint64_t pc, uint64_t instructions);
    void select_fallback(Decline, Policy);
    void record_fallback(uint64_t instructions, uint64_t ns);
    uint64_t reference_paths() const;
    void charge_invalid();
    void invalidate_jump_pages();
    void after_reference_resume(bool invalid_instruction);
    void invalidate(uint64_t address, uint64_t size);
    void frame(uint64_t);
    bool primary_execution() const;
    bool checkpoint_ready() const;
    bool cold_active() const;
    bool detailed_timing() const;
    bool enable_coverage(uint64_t sequence);
    bool prepare(uint8_t&, std::chrono::steady_clock::time_point, uint64_t* startup_reads = nullptr);
    void begin();
    void end(uint64_t charged, bool budget);
};
}
