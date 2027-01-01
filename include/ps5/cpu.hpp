#pragma once
#include <array>
#include <chrono>
#include <functional>
#include <stdexcept>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace ps5::checkpoint { class Archive; }

namespace ps5::cpu {
struct Registers {
    uint64_t rip{}, rsp{}, fs{}, rax{}, rdi{}, r11{}, rsi{}, rdx{}, rcx{}, r8{}, r9{}, rbp{};
};
// Preserved GPRs outside the ordinary exit (which includes RBP and RSP).
struct PreservedGprs {
    uint64_t rbx{}, r12{}, r13{}, r14{}, r15{};
    bool operator==(const PreservedGprs&) const = default;
};
// Additional SysV state for a paused guest's setjmp service. RBP and
// the stack pointer are already part of the ordinary service exit.
struct JumpState {
    uint64_t rbx{}, r12{}, r13{}, r14{}, r15{};
    uint16_t fpcw{};
    uint32_t mxcsr{};
};
enum class Reason { service, fault, cancelled, budget, stopped };
struct Exit {
    Reason reason;
    Registers state;
    std::string detail;
    uint64_t trap_pc{}; // Service or rejected trap site, independent of the saved resume RIP.
    std::optional<uint64_t> fault_address{}; // Guest memory access, including a fault at zero.
};
enum class CopyResult { ok, overflow, unmapped, protected_access };
// Borrowed by services while guest execution is paused. Validate the whole
// range before copying in either direction. Empty ranges always succeed.
struct GuestMemory {
    virtual ~GuestMemory() = default;
    [[nodiscard]] virtual CopyResult read(uint64_t address, std::span<uint8_t>) = 0;
    [[nodiscard]] virtual CopyResult write(uint64_t address, std::span<const uint8_t>) = 0;
    // Optional bulk fill. Backends must preflight the entire destination
    // before writing any part. A backend without that capability fails closed.
    [[nodiscard]] virtual CopyResult fill(uint64_t, uint8_t, size_t size) {
        return size ? CopyResult::protected_access : CopyResult::ok;
    }
    // Optional read-only comparison for paused GPU output validation.
    // nullopt requires a checked read. No callback, write or host pointer
    // may escape the comparison, including on fallback.
    [[nodiscard]] virtual std::optional<bool> compare_snapshot(uint64_t, std::span<const uint8_t>) {
        return std::nullopt;
    }
    // Optional bounded byte scan for paused services. Return the first NUL
    // offset, limit if absent, or nullopt to retry via ordinary reads. Never
    // consume a byte beyond the terminator or publish a later GPU write.
    [[nodiscard]] virtual std::optional<size_t> scan_zero(uint64_t, size_t) {
        return std::nullopt;
    }
};
struct PrtRange { uint64_t address, size; };
struct GpuWriteRange {
    uint64_t address, size;
    // Exact guest polls and subsequent acknowledgements may run ahead.
    // Host copies, partial accesses and unpolled stores wait for retirement.
    std::optional<uint64_t> virtual_ticket{};
    // A pinned GPU input permits concurrent reads. CPU writes still join.
    bool read_only{};
};
struct Engine {
    virtual ~Engine() = default;
    virtual GuestMemory& memory() = 0;
    // Privileged loader and diagnostic access. Never pass Engine to services.
    // Page-aligned guest mappings. ELF PF_R=4, PF_W=2, PF_X=1.
    virtual void map(uint64_t address, uint64_t size, unsigned flags) = 0;
    // While paused, grant GPU reads and set ELF data permissions (4 or 6)
    // on a nonempty 16 KiB-aligned guest range. Queries may cover subranges.
    virtual void protect_data(uint64_t, uint64_t, unsigned) {
        throw std::runtime_error("unsupported_data_protection");
    }
    // CPU read/write with GPU read-only access to data pages.
    virtual void protect_gpu_readonly(uint64_t, uint64_t) {
        throw std::runtime_error("unsupported_data_protection");
    }
    [[nodiscard]] virtual bool gpu_readable(uint64_t, uint64_t) const { return false; }
    [[nodiscard]] virtual bool gpu_writable(uint64_t, uint64_t) const { return false; }
    // A single pending GPU submission. Only conflicting accesses wait,
    // except for a virtual ticket poll. Only the engine owner
    // retires it. A false return requires synchronous publication instead.
    virtual bool defer_gpu_writes(std::span<const GpuWriteRange>, std::function<void()>) { return false; }
    virtual void finish_gpu_writes() {}
    // Optional partial RW page and saved-context service ABI.
    virtual void map_tail(uint64_t, uint64_t) { throw std::runtime_error("unsupported_tail"); }
    // Optional second stop for a checked, statically linked service. A
    // zero entry disarms it for this context. The guest executes its own RET.
    virtual void set_service_stop(unsigned, uint64_t) {
        throw std::runtime_error("unsupported_service_stop");
    }
    virtual void service_ret(unsigned, uint64_t, uint64_t, uint64_t, uint64_t) {
        throw std::runtime_error("unsupported_service_ret");
    }
    virtual void set_rax(unsigned, uint64_t) { throw std::runtime_error("unsupported_rax"); }
    virtual std::array<float, 2> scalar_args(unsigned) { throw std::runtime_error("unsupported_xmm"); }
    virtual void set_scalar_result(unsigned, float) { throw std::runtime_error("unsupported_xmm"); }
    virtual double double_arg(unsigned, unsigned = 0) { throw std::runtime_error("unsupported_xmm"); }
    virtual void set_double_result(unsigned, double) { throw std::runtime_error("unsupported_xmm"); }
    virtual void write(uint64_t address, std::span<const uint8_t>) = 0;
    virtual void read(uint64_t address, std::span<uint8_t>) = 0;
    virtual unsigned create(Registers) = 0;
    virtual void set_r11(unsigned thread, uint64_t value) = 0;
    virtual Exit run(unsigned thread, uint64_t budget,
                     std::chrono::steady_clock::time_point deadline, uint64_t stop = 0) = 0;
    // Optional exact C3 at a paused, verified service trap. A declining
    // engine leaves the context untouched for the ordinary dispatch.
    virtual std::optional<Exit> try_checked_service_ret(
            unsigned, uint64_t, std::chrono::steady_clock::time_point,
            uint64_t, const Exit&) { return std::nullopt; }
    // True once an instruction passed the dispatch guards, even if it faulted.
    virtual bool began_execution() const = 0;
    virtual void profile_frame(uint64_t) {}
    virtual void cancel() = 0;
    // Prebuilt descriptor collectors use the original Engine slots through
    // cancel(). Append new virtuals here to preserve those call sites.
    // Paused engine only. Load onto a freshly prepared guest and discard on error.
    virtual void checkpoint_state(ps5::checkpoint::Archive&) {
        throw std::runtime_error("unsupported_checkpoint_backend");
    }
    virtual JumpState jump_state(unsigned) { throw std::runtime_error("unsupported_jump_state"); }
    // Paused owner only. Remove a page-aligned subrange of one data mapping.
    virtual void unmap_data(uint64_t, uint64_t) {
        throw std::runtime_error("unsupported_data_unmap");
    }
    // Paused owner only. Reinitialize a retired, unscheduled worker slot.
    virtual void reset_thread(unsigned, Registers) {
        throw std::runtime_error("unsupported_thread_reset");
    }
    // Paused owner only. Replace the sorted, unbacked partially resident
    // texture ranges. GPU reads see zeros without creating CPU mappings.
    virtual void set_prt_ranges(std::span<const PrtRange>) {
        throw std::runtime_error("unsupported_prt");
    }
    // Paused owner only. Give the GPU RW access while denying all guest
    // CPU accesses. Privileged Engine::read/write still reach the backing.
    virtual void protect_gpu_only(uint64_t, uint64_t) {
        throw std::runtime_error("unsupported_data_protection");
    }
    // Map fresh device storage while paused. Backends may avoid creating
    // a guest CPU view until its permissions are actually changed.
    virtual void map_gpu_only(uint64_t address, uint64_t size) {
        if (!size || (address | size) % 16384 || size > UINT64_MAX - address)
            throw std::invalid_argument("invalid_mapping");
        map(address, size, 6);
        try { protect_gpu_only(address, size); }
        catch (...) {
            unmap_data(address, size);
            throw;
        }
    }
    // Paused owner only. Never spill or access guest memory. Decline if
    // the complete current bank cannot be observed for this worker.
    [[nodiscard]] virtual std::optional<PreservedGprs> observe_preserved_gprs(unsigned) const {
        return std::nullopt;
    }
    // Paused loader only. Remove one complete image mapping on rollback or
    // final unload. The loader owns the list of addresses and extents.
    virtual void unmap_module_segment(uint64_t, uint64_t) {
        throw std::runtime_error("unsupported_module_unmap");
    }
    // Paused owner only. Share one whole GPU-only allocation at a new
    // address. All views, including the original, must be retired together.
    // A false return leaves the mappings untouched.
    [[nodiscard]] virtual bool map_gpu_alias(uint64_t, uint64_t, uint64_t) { return false; }
    [[nodiscard]] virtual bool unmap_gpu_aliases(std::span<const uint64_t>, uint64_t) { return false; }
};
// Initializers and exit handlers use fresh registers on the session owner.
// Neither creates another logical guest thread.
unsigned create_constructor(Engine&, Registers);
// Called by the paused owner only. The saved guest context remains valid.
void release_guest_host(Engine&, unsigned thread);
bool arm_native_active(const Engine&);
bool arm_native_service_timing(const Engine&);
// Native execution requires admission after mapping and before the first run.
// A preparation-only engine can validate mappings but cannot dispatch a guest.
std::unique_ptr<Engine> native_arm64();
std::unique_ptr<Engine> preparation_engine();
bool arm_cold_available();
bool prepare_arm_session(Engine&, std::chrono::steady_clock::time_point);
// Build capability only. The dispatcher validates guest text at execution.
bool generated_arm_available(bool checked_plan);
void enable_loop_batching(Engine&);
void enable_native_instruction_guard(Engine&);
// Enable scoped SIMD handling in Unicorn and the checked FEX fallback before execution.
void enable_scoped_vdivss(Engine&);
// Install before execution. Clear with (nullptr, nullptr) while paused
// before destroying the caller-owned clock context.
void set_scoped_tsc(Engine&, void* context, uint64_t (*read)(void*));
}
