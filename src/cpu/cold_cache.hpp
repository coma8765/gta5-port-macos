#pragma once

#include "native_program.hpp"
#include <memory>
#include <span>
#include <vector>

namespace ps5::cpu::cold::cache {

#if defined(__aarch64__) && defined(__ARM_NEON)
inline constexpr uint64_t capabilities = arm_native::ProgramDescriptor::arm64 | arm_native::ProgramDescriptor::neon;
#else
inline constexpr uint64_t capabilities = 0;
#endif
inline constexpr uint32_t emitter_revision = 1;
inline constexpr size_t max_entries = 16, max_recipes = 4096;

// The caller supplies the actual immutable allocation, its C2 descriptor
// and all emitter options. Epoch-specific state never becomes a key.
struct Key {
    arm_native::ProgramDescriptor descriptor;
    uint64_t options{};
    uint64_t host{capabilities};
    uint32_t revision{emitter_revision};
    uint32_t reserved{};
};

enum class Kind : uint32_t { register_loop = 1 };
struct Recipe {
    uint32_t offset, size;
    Kind kind{Kind::register_loop};
};

// A recipe can only request fresh analysis of a reached PC. It cannot
// authorize a translation, skip a guard or select a native target.
struct Lease { std::vector<Recipe> recipes; };
enum class Status { disabled, missing, incompatible, image, invalid, corrupt, busy, io, hit, stored };
struct Result {
    Status status{Status::disabled};
    std::shared_ptr<const Lease> lease;
    uint64_t elapsed_ns{};
    uint32_t bytes{}, records{}, evicted{}, reads{}, writes{};
    bool writing{};
    void report() const;
};

bool enabled();
Result load(const Key&, std::span<const uint8_t> immutable_rx);
Result store(const Key&, std::span<const uint8_t> immutable_rx, std::span<const Recipe> completed);

}
