#pragma once
#include "gpu/shader/interpolation_msl.hpp"
#include "gpu/shader/masked.hpp"

namespace ps5::gpu {
inline std::string emit_masked(const MaskedProgram& program) {
    return interpolation_msl::emit(program.products(), program.key());
}
}
