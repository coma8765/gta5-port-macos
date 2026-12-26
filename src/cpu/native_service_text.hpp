#pragma once
#include "ps5/cpu.hpp"

namespace ps5::cpu {
// Borrowed by the paused session owner. An epoch of zero forbids both
// lookup and publication, even when a previous proof still matches.
struct NativeServiceText {
    virtual uint64_t service_text_epoch() const = 0;
    virtual bool read_service_text(uint64_t address, std::span<uint8_t> bytes) = 0;
    // Copy from a paused service exit only. No permission, synchronization or
    // bytes are retained. A decline must go through the ordinary guest read.
    virtual bool read_service_operand(uint64_t address, std::span<uint8_t> bytes) = 0;
    // Unary float imports only. These are independent scalar transfers.
    // Neither holds a vector or a context across an intervening host call.
    virtual bool read_service_float(unsigned thread, float& value) = 0;
    virtual bool write_service_float(unsigned thread, float value) = 0;
protected:
    ~NativeServiceText() = default;
};
NativeServiceText* native_service_text(Engine&);
}
