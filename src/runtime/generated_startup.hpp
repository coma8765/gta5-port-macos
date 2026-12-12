#pragma once
#include "ps5/cpu.hpp"
#include <map>
#include <vector>

namespace ps5::runtime {
// Generated ELF qualification only. Supply a fresh engine and immutable inputs.
// Discard the engine on failure. No private ABI, service or lazy binding support.
using GeneratedImages = std::map<std::string, std::vector<uint8_t>, std::less<>>;
unsigned start_generated(cpu::Engine&, const GeneratedImages&, std::span<const std::string> argv,
                         std::chrono::steady_clock::time_point deadline);
}
