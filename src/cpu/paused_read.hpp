#pragma once
#include "ps5/cpu.hpp"

namespace ps5::cpu {
// Paused owner only. A speculative read must never trigger retirement.
// A true result still requires the ordinary checked GuestMemory::read.
bool unfenced_read(const Engine&, uint64_t address, size_t size);
}
