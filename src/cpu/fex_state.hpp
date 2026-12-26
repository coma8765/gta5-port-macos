#pragma once

#include <cstdint>
#include <unicorn/unicorn.h>

namespace FEXCore::Context { class Context; }
namespace FEXCore::Core { struct InternalThreadState; }

namespace ps5::cpu {
// Bits follow the x86 encoding order. Reads include any old destination
// lanes that survive a partial write. Only full arithmetic flag outputs
// are supported. No instruction may depend on the input condition codes.
struct FexRegs {
    uint16_t read{}, write{}, vread{}, vwrite{};
    bool flags{}, logical{}, banks{};
};

// Non-null on export. No Unicorn code executes inside a FEX dispatch,
// so the entry EFLAGS still supplies the non-arithmetic bits.
struct FexExit {
    uint64_t pc;
    uint32_t flags;
    uint32_t* mxcsr;
    bool publish_pc{true};
    // A native-only prefix can supply the arithmetic bits directly.
    // flags still holds the unmodified Unicorn entry word.
    bool compact{};
    uint32_t compact_flags{};
    constexpr uint32_t merged_flags(uint32_t result) const {
        constexpr uint32_t arithmetic = 0x8d5; // CF PF AF ZF SF OF
        return (flags & ~arithmetic) | (result & arithmetic);
    }
};

// A failed export is fatal to the current run. Never replay after a
// potentially partial write to the authoritative Unicorn context.
bool transfer(uc_engine*, FEXCore::Context::Context&, FEXCore::Core::InternalThreadState*,
              FexRegs, FexExit*);
}
