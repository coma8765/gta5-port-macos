#pragma once
#include "gpu/commands.hpp"
#include <cstdlib>
#include <string_view>

namespace ps5::gpu {
// Shared by the scoped adapter and its extended stream compiler only.
// Like AnyPS5 PacketExecution.cpp, recovery is opt-in. Require explicit 1.
inline IndexedRegisterPolicy indexed_context_policy() {
    const char* value = std::getenv("APS5_SKIP_INVALID_INDIRECT_REGISTERS");
    return value && std::string_view(value) == "1"
        ? IndexedRegisterPolicy::skip_invalid_context : IndexedRegisterPolicy::strict;
}
}
