#pragma once

#include "gpu/compiled_draw.hpp"

namespace ps5::gpu {
CompiledDraw read_compiled_draw(std::span<const uint8_t> capture, const char* const paths[4]);
int replay_compiled_draw(const CompiledDraw&, const SubmissionCapture&, const char* const metal_paths[2],
                         bool pixels);
}
