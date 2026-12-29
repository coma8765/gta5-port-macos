#pragma once
#include "ps5/cpu.hpp"

// Independent controls for generated fixtures and differential tests only.
// Live sessions must use native_arm64() and pass ARM admission.
namespace ps5::cpu {
std::unique_ptr<Engine> unicorn();
class FexMemory;
// The caller must destroy the engine before its borrowed memory.
std::unique_ptr<Engine> shared_unicorn(FexMemory&);
std::unique_ptr<Engine> fexcore(bool aot = false);
bool fexcore_primary_available();
void enable_rosetta(Engine&);
void enable_arm64_batches(Engine&);
struct NativeBlockStats { uint64_t iterations{}, bytes{}, plain_hits{}; };
NativeBlockStats native_block_stats(const Engine&);
void enable_native_blocks(Engine&);
}
