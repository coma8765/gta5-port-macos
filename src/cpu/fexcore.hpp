#pragma once
#include <cstdint>
#include <memory>
#include <chrono>
#include <unicorn/unicorn.h>

namespace ps5::cpu {
struct Registers;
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
#ifdef PS5_ARM_SERVICE_RESUME
        uint32_t resume_mxcsr{};
#endif
    };
    bool enable_lazy_state();
#ifdef PS5_ARM_SERVICE_RESUME
    bool matches_math_trap(const Registers&) const;
    void resume_math_at(uint64_t);
    uint64_t math_resume_hits() const;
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
    void overlay(Registers&, bool committed_ret = false);
    bool write_pending(int reg, uint64_t value);
#ifdef PS5_ARM_NATIVE_HEADER
    bool read_pending_xmm(int reg, void* value);
    bool write_pending_xmm(int reg, const void* value);
#endif
    Boundary dispatch(uc_engine*, Run&);
    bool entry(uint64_t pc);
    void observe_reentry(uint64_t pc, uint64_t instructions);
    void select_fallback(Decline, Policy);
    void record_fallback(uint64_t instructions, uint64_t ns);
    void charge_invalid();
    void invalidate_jump_pages();
    void after_reference_resume(bool invalid_instruction);
    void invalidate();
    void frame(uint64_t);
    bool primary_execution() const;
    bool detailed_timing() const;
    bool enable_coverage(uint64_t sequence);
    bool prepare(uint8_t&, std::chrono::steady_clock::time_point);
    void begin();
    void end(uint64_t charged, bool budget);
};
}
