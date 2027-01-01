#pragma once

#include <array>
#include <cstdint>
#include <type_traits>

namespace ps5::cpu::arm_native {

// Versioned program metadata contains only values. Linked code and any
// future loader bind ordinals to host symbols separately, inside the CPU.
enum class Ownership : uint32_t { checked, standalone, owner };
enum class Services : uint32_t { checked_scalar_v1 = 1 };
enum class Exit : uint32_t { service, stop, yield, cancelled, invalidated, fetch, fence, unsupported };

inline constexpr uint64_t max_text_bytes = 256ULL << 20;

constexpr bool valid_text_range(uint64_t base, uint64_t size) {
    constexpr uint64_t limit = 1ULL << 47;
    return base && base < limit && size && size <= max_text_bytes && size <= limit - base;
}

struct Image {
    uint64_t base{}, size{};
    std::array<uint8_t, 32> sha256{};
};

// Image 0 is the main RX range, followed by libraries in manifest order.
// A typed discovery, a linked entry and a pure comparison are independent.
// unsigned_key is the width of an ascending leading key (zero if unproved).
struct Callback {
    enum class Kind : uint8_t { atexit, bsearch, cxa_atexit, posix_thread_create, qsort, thread_create };
    static constexpr uint32_t no_entry = UINT32_MAX;
    uint32_t offset, entry;
    uint16_t image;
    Kind kind;
    uint8_t unsigned_key;
};
static_assert(sizeof(Callback) == 12 && std::is_trivially_copyable_v<Callback>);

// An invocation-local result. No program, entry pointer or memory grant escapes
// the dispatcher. A compiled entry remains evidence only until a consumer can
// enter it through the scheduler.
struct CallbackProof {
    enum class Status { no_owner, stale, wrong_image, absent, wrong_abi, unsupported, proven };
    Status status{Status::no_owner};
    uint8_t unsigned_key{};
};

struct CallbackTarget {
    uint64_t base, size, pc;
    Callback::Kind kind;
};

struct Relocation {
    enum class Target : uint32_t { entry, service };
    uint64_t code_offset;
    Target target;
    uint32_t ordinal;
};

struct ProgramDescriptor {
    static constexpr uint32_t version = 1, compiler = 1;
    static constexpr uint64_t arm64 = 1, neon = 2;
    uint32_t abi{version}, generator{compiler};
    uint64_t required_cpu{arm64 | neon};
    Ownership ownership{};
    Services services{Services::checked_scalar_v1};
    Image image{};

    constexpr bool compatible(uint64_t host) const {
        if (abi != version || generator != compiler || !(required_cpu & arm64) || (required_cpu & ~host) ||
            services != Services::checked_scalar_v1) return false;
        if (ownership == Ownership::owner)
            return valid_text_range(image.base, image.size);
        return (ownership == Ownership::checked || ownership == Ownership::standalone) &&
               !image.base && !image.size;
    }
};
static_assert(sizeof(ProgramDescriptor) == 72 && sizeof(Relocation) == 16);
static_assert(std::is_trivially_copyable_v<ProgramDescriptor>);

constexpr ProgramDescriptor owner_descriptor(uint32_t version, uint32_t generator, uint64_t base,
                                              uint64_t size, std::array<uint8_t, 32> digest) {
    return {.abi=version, .generator=generator, .ownership=Ownership::owner, .image={base, size, digest}};
}

// Session-only ABI v1. Each bank borrows 16 GPRs and the two 16x128-bit
// halves of the owned YMM bank. Flags are compact x86 EFLAGS. Every exit
// publishes the next PC, remaining charge and sticky vector dirty mask.
// TLS is read-only. No pointer in this structure is persistent metadata.
struct Bank {
    uint64_t* gpr;
    void* lo;
    void* hi;
    uint64_t pc, left, tls;
    uint32_t flags, mxcsr;
    bool fp_enabled;
    uint16_t dirty{};
};
static_assert(std::is_standard_layout_v<Bank> && sizeof(Bank) == 64);

}
