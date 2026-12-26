#pragma once
#include "ps5/cpu.hpp"

namespace ps5::cpu {
// Borrowed by the paused session owner. An epoch of zero forbids both
// lookup and publication, even when a previous proof still matches.
struct NativeServiceText {
#ifdef PS5_ARM_SERVICE_RESUME
    // Only after the ordinary math guards. The next checked RET still owns
    // all validation and charging. No instruction or guest access here.
    virtual void arm_math_resume(unsigned, const Exit&) {}
    virtual uint64_t math_resume_hits() const { return 0; }
#endif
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
