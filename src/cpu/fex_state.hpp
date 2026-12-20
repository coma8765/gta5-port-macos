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
    bool flags{}, logical{};
};

// A failed export is fatal to the current run. Never replay after a
// potentially partial write to the authoritative Unicorn context.
bool transfer(uc_engine*, FEXCore::Context::Context&, FEXCore::Core::InternalThreadState*,
              FexRegs, bool to_fex);
}
