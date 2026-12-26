#pragma once
#include "ps5/cpu.hpp"

namespace ps5::cpu {
// Borrowed by the paused session owner. A zero epoch denies the operation.
struct NativeServiceText {
    // An existing CALL/PLT proof can outlive an unrelated GPU submission.
    // Only service_text_epoch() authorizes collecting a new proof.
    virtual uint64_t service_proof_epoch(uint64_t slot) const = 0;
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
