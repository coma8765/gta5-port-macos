#pragma once
#include "gpu/submission.hpp"

namespace archive_graphics {
// Isolated offscreen diagnostic. No queue retirement or display publication.
constexpr unsigned side = 8;
using Pixels = std::array<float, side * side * 4>;
Pixels probe_draw(const ps5::gpu::CommandEvent&, const ps5::gpu::WordBuffer& vertex,
                  const ps5::gpu::WordBuffer& fragment, std::span<const ps5::gpu::Snapshot>);
enum class OutputKind { counter, buffer, image };
int replay(const char* submission, uint64_t address = 0, OutputKind kind = OutputKind::counter);
int scan(const char* directory);
}
