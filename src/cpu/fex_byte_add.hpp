#pragma once

#include "fex_memory.hpp"
#include "instruction_pattern.hpp"
#include <arm_neon.h>
#include <atomic>
#include <cstring>

namespace ps5::cpu::byte_add {
// Signed dword induction, two byte inputs and one truncating byte store.
// All five frame displacements vary independently. Check the complete
// instruction stream including the terminating test and the backedge.
constexpr unsigned width = 70, lanes = 16, steps = 19, cost = lanes * steps;
constexpr unsigned offset[steps] = {0,3,6,12,16,20,24,28,32,36,38,43,45,49,53,56,59,62,65};

constexpr auto pattern(uint8_t i, uint8_t bound, uint8_t a, uint8_t b, uint8_t c) {
    Pattern<width> p;
    p.emit({0x8b,0x45,i}); p.emit({0x3b,0x45,bound});
    p.emit({0x0f,0x8d}); p.branch(width);
    p.emit({0x48,0x8b,0x45,a}); p.emit({0x48,0x63,0x4d,i});
    p.emit({0x0f,0xb6,0x04,0x08});
    p.emit({0x48,0x8b,0x4d,b}); p.emit({0x48,0x63,0x55,i});
    p.emit({0x0f,0xb6,0x0c,0x11});
    p.emit({0x01,0xc8}); p.emit({0x25}); p.word(255);
    p.emit({0x88,0xc2});
    p.emit({0x48,0x8b,0x45,c}); p.emit({0x48,0x63,0x4d,i});
    p.emit({0x88,0x14,0x08});
    p.emit({0x8b,0x45,i}); p.emit({0x83,0xc0,1}); p.emit({0x89,0x45,i});
    p.emit({0xe9}); p.branch(0);
    return p;
}
static_assert(pattern(0,0,0,0,0).cursor == width);

inline bool matches(const uint8_t* op) {
    if (op[0] != 0x8b || op[1] != 0x45 || op[65] != 0xe9) return false;
    const auto expected = pattern(op[2], op[5], op[15], op[27], op[48]);
    return !std::memcmp(op, expected.code.data(), width);
}

struct Result {
    unsigned retired{};
    unsigned advance{};
    uint32_t flags{};
    bool cancelled{};
};

// Only used on the last completed iteration and on an interrupted lane.
// All admitted addends and the final index are nonnegative signed dwords.
// The signed comparison is strictly less and cannot overflow.
inline uint32_t status(uint32_t result, bool carry = false, bool auxiliary = false) {
    return (carry ? 1u : 0u) | (std::popcount(uint8_t(result)) % 2 ? 0u : 4u) |
           (auxiliary ? 16u : 0u) | (!result ? 64u : 0u) | ((result >> 31) << 7);
}

template<class Poll>
Result execute(FexMemory& memory, const uint8_t* op, uint64_t* regs, Poll cancelled) {
    const auto bp = regs[5];
    if (bp < 128 || bp >= (1ULL << 47) - 136) return {};
    auto slot = [&](unsigned pos) { return bp + int8_t(op[pos]); };
    const auto index = slot(2);
    auto* counter = memory.lookup(index, 4, 6);
    if (!counter || index % 4) return {};
    uint32_t i, bound;
    std::memcpy(&i, counter, 4);
    std::atomic_thread_fence(std::memory_order_acquire);
    auto overlaps = [](uint64_t x, unsigned m, uint64_t y, unsigned n) {
        return x < y + n && y < x + m;
    };
    auto read = [&](unsigned pos, auto& value) {
        const auto addr = slot(pos);
        if (addr % sizeof(value) || overlaps(index, 4, addr, sizeof(value))) return false;
        auto* src = memory.ordinary_read(addr, sizeof(value));
        if (!src) return false;
        std::memcpy(&value, src, sizeof(value));
        std::atomic_thread_fence(std::memory_order_acquire);
        return true;
    };
    uint64_t a, b, c;
    if (!read(5, bound) || bound > INT32_MAX || i > bound || bound - i < lanes ||
        !read(15, a) || !read(27, b) || !read(48, c)) return {};
    for (auto base : {a,b,c}) {
        if (base >= (1ULL << 47) - i - lanes || (base + i) % 4096 > 4096 - lanes ||
            overlaps(base + i, lanes, bp - 128, 264)) return {};
    }
    if (overlaps(c+i, lanes, a+i, lanes) || overlaps(c+i, lanes, b+i, lanes)) return {};
    const auto* lhs = memory.ordinary_read(a+i, lanes);
    const auto* rhs = memory.ordinary_read(b+i, lanes);
    auto* out = memory.lookup(c+i, lanes, 6);
    if (!lhs || !rhs || !out) return {};

    // The paused owner has exclusive ordinary RAM. No publication, traps,
    // deadlines or observable stops are allowed inside this chunk.
    const auto left = vld1q_u8(lhs);
    std::atomic_thread_fence(std::memory_order_acquire);
    const auto right = vld1q_u8(rhs);
    std::atomic_thread_fence(std::memory_order_acquire);
    uint8_t sums[lanes];
    vst1q_u8(sums, vaddq_u8(left, right));
    auto publish = [](uint8_t* dst, const void* value, unsigned size) {
        std::atomic_thread_fence(std::memory_order_release);
        std::memcpy(dst, value, size);
    };
    unsigned n = 0;
    while (n < cost && !cancelled()) ++n;
    const unsigned done = n / steps, tail = n % steps;
    uint32_t flags = 0;
    if (done) {
        publish(out, sums, done);
        i += done;
        publish(counter, &i, 4);
        regs[0] = i;
        regs[1] = i - 1;
        regs[2] = ((i - 1) & ~255u) | sums[done - 1];
        flags = status(i, false, !(i & 15));
    }
    // Precisely materialize any partial instruction prefix on cancellation.
    // The caller preserves incoming flags when no arithmetic has retired.
    if (tail >= 1) regs[0] = i;
    if (tail >= 2) flags = status(i - bound, true, (i & 15) < (bound & 15));
    if (tail >= 4) regs[0] = a;
    if (tail >= 5) regs[1] = i;
    if (tail >= 6) regs[0] = left[done];
    if (tail >= 7) regs[1] = b;
    if (tail >= 8) regs[2] = i;
    if (tail >= 9) regs[1] = right[done];
    if (tail >= 10) {
        regs[0] += regs[1];
        flags = status(regs[0], false, (left[done] & 15) + (right[done] & 15) >= 16);
    }
    if (tail >= 11) flags = status(regs[0] &= 255);
    if (tail >= 12) regs[2] = (i & ~255u) | sums[done];
    if (tail >= 13) regs[0] = c;
    if (tail >= 14) regs[1] = i;
    if (tail >= 15) publish(out + done, sums + done, 1);
    if (tail >= 16) regs[0] = i;
    if (tail >= 17) flags = status(++regs[0], false, (i & 15) == 15);
    if (tail >= 18) publish(counter, &regs[0], 4);
    return {n, offset[tail], flags, n < cost};
}
}
