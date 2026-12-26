#pragma once
#include "ps5/cpu.hpp"

namespace ps5::cpu {
// Borrowed by the paused session owner. An epoch of zero forbids both
// lookup and publication, even when a previous proof still matches.
struct NativeServiceText {
    virtual uint64_t service_text_epoch() const = 0;
    virtual bool read_service_text(uint64_t address, std::span<uint8_t> bytes) = 0;
protected:
    ~NativeServiceText() = default;
};
NativeServiceText* native_service_text(Engine&);
}
