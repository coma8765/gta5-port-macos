#pragma once
#include "ps5/cpu.hpp"
#include <atomic>
#include <stop_token>

namespace ps5::cpu {
// Borrowed synchronously for one owner dispatch. Only the prepared runtime
// can authorize a helper. Guest values never select a host address directly.
struct NativeScalarService {
    using Helper = float (*)(float);
    void* context{};
    Helper (*admit)(void*, uint64_t pc, uint64_t rsp, uint64_t fs,
                    uint64_t ret, uint64_t slot, uint64_t plt){};
    std::stop_token cancel;
    uint64_t max_calls{}, completed{}, pending_ret{};
    // Only scoped Automatic lends its outer interrupt flag. Its checked RET
    // spends the first charge of the next finite quantum.
    struct Scoped {
        const std::atomic_bool& interrupted;
        struct Stats {
            uint64_t direct{}, stack{}, site{}, binding{}, cancelled{};
            std::chrono::steady_clock::duration provider{};
        }* stats{};
    }* scoped{};
};

namespace arm_native {
// A committed INT3 closes the current quantum. DT-init dispatches RET
// separately. Scoped Automatic charges it against the continuation.
struct ScalarRun {
    NativeScalarService& calls;
    uint64_t quantum;
    void* owner;
    bool (*invoke)(ScalarRun&, uint64_t plt, uint64_t slot, uint64_t trap, uint64_t rsp, uint8_t* xmm);
    uint64_t closed{}, fs{}, target{};
};
}

// Borrowed by the paused session owner. An epoch of zero forbids both
// lookup and publication, even when a previous proof still matches.
struct NativeServiceText {
    // Inspect immutable instructions, including execute-only text. This
    // grants no guest data access and cannot publish a pending GPU write.
    virtual bool read_scalar_text(uint64_t, std::span<uint8_t>) { return false; }
    virtual Exit run_with_scalar(unsigned, uint64_t, std::chrono::steady_clock::time_point,
                                 uint64_t, NativeScalarService&) {
        throw std::logic_error("unsupported_native_scalar_run");
    }
#ifdef PS5_ARM_SERVICE_PROBE
    struct Snapshot { bool resident{}, native{}, gpu_pending{}; };
    virtual Snapshot service_snapshot(unsigned) const { return {}; }
    // Diagnostic only. Begin just before the existing operand reads. The
    // observation can be checked once against the next committed RET.
    struct Continuation {
        bool eligible{}, gpu_pending{}, resident{}, charged{}, operands{};
        uint64_t xmm0{}, xmm1{}, token{};
        bool operator==(const Continuation&) const = default;
    };
    virtual void begin_observation(unsigned, const Exit&) const {}
    virtual Continuation observe_service(unsigned, const Exit&, uint64_t, uint64_t) const { return {}; }
    virtual bool verify_service(unsigned, const Continuation&, const Exit&, uint64_t, unsigned) const {
        return false;
    }
#endif
    virtual uint64_t service_text_epoch() const = 0;
    virtual bool read_service_text(uint64_t address, std::span<uint8_t> bytes) = 0;
    // Copy from a paused service exit only. No permission, synchronization or
    // bytes are retained. A decline must go through the ordinary guest read.
    virtual bool read_service_operand(uint64_t address, std::span<uint8_t> bytes) = 0;
protected:
    ~NativeServiceText() = default;
};
NativeServiceText* native_service_text(Engine&);
}
