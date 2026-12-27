#pragma once

#include "ps5/cpu.hpp"

namespace ps5::cpu {
// Paused owner only. Replace one complete GPU-writable data allocation
// with a GPU-only sparse view. False leaves mappings intact and requests
// the ordinary journaled path.
bool try_detach_prt(Engine&, uint64_t address, uint64_t size, std::span<const PrtRange>);
}
