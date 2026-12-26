#pragma once
#include "ps5/cpu.hpp"

namespace ps5::cpu {
// Borrowed by the paused session owner. An epoch of zero forbids both
// lookup and publication, even when a previous proof still matches.
struct NativeServiceText {
#ifdef PS5_ARM_SERVICE_PROBE
    struct Snapshot { bool resident{}, native{}, gpu_pending{}; };
    virtual Snapshot service_snapshot(unsigned) const { return {}; }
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
