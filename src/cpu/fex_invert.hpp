#pragma once

#include "complement_copy.hpp"
#include "fex_memory.hpp"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>

namespace ps5::cpu::invert {
constexpr unsigned width = complement_copy::copy_width, steps = complement_copy::copy_cost;
constexpr unsigned lanes = 1024 / steps, cost = lanes * steps;
constexpr unsigned offset[steps] = {0,5,11,17,22,27,31,34,36,41,48,51,55,58,62};

inline bool match(const uint8_t* op) {
    return op && *op == 0x48 && complement_copy::matches<false>(op);
}

struct Plan {
    uint32_t index{};
    unsigned count{};
    uint8_t* counter{};
    const uint8_t* src{};
    uint8_t* dst{};
    uint64_t source{}, destination{};
    uint32_t bound{};
};

// One paused owner and one uninterrupted slice. The caller checks the stop,
// service, GPU, flags and deadline gates. A plan cannot survive any reentry.
inline Plan plan(FexMemory& memory, const uint8_t* op, uint64_t pc,
                 const uint64_t* regs, unsigned limit) {
    constexpr uint64_t end = uint64_t{1} << 47;
    const uint64_t sp = regs[4];
    if (limit < steps || pc >= end || pc % 4096 > 4096 - width ||
        sp < 128 || sp >= end - 8 || !match(op)) return {};
    const uint64_t slot = sp + int8_t(op[4]);
    if (slot % 4 || (slot + 4) % 8 || slot % 4096 > 4096 - 12) return {};
    auto* counter = memory.lookup(slot, 4, 6);
    auto* pointer = memory.ordinary_read(slot + 4, 8);
    if (!counter || !pointer) return {};
    using complement_copy::load;
    const auto i = load<uint32_t>(counter);
    const auto source = load<uint64_t>(pointer);
    std::atomic_thread_fence(std::memory_order_acquire);
    const auto bound = load<uint32_t>(op + 7);
    const uint64_t destination = pc + 48 + int64_t(load<int32_t>(op + 44));
    if (i >= bound || source >= end - i || destination >= end - i) return {};
    const auto a = source + i, b = destination + i;
    const unsigned count = std::min({lanes, limit / steps, bound - i,
                                     4096u - unsigned(a % 4096), 4096u - unsigned(b % 4096)});
    auto outside = [&](uint64_t p) { return p + count <= sp - 128 || p >= sp + 8; };
    if (!outside(a) || !outside(b) || (a < b + count && b < a + count)) return {};
    auto* src = memory.ordinary_read(a, count);
    auto* dst = memory.lookup(b, count, 6);
    if (!src || !dst) return {};
    return {i, count, counter, src, dst, source, destination, bound};
}

struct Result {
    unsigned retired{}, advance{};
    uint32_t flags{};
    bool cancelled{};
};

inline uint32_t status(uint32_t x, bool carry = false, bool aux = false) {
    return (carry ? 1u : 0u) | (std::popcount(uint8_t(x)) % 2 ? 0u : 4u) |
           (aux ? 16u : 0u) | (x ? 0u : 64u) | ((x >> 31) << 7);
}

// Poll once per guest instruction. Ordinary RAM is private to this owner
// through publication. Preserve incoming flags if fewer than two retired.
template<class Poll>
Result execute(const Plan& p, uint64_t* regs, Poll cancelled) {
    const unsigned budget = p.count * steps;
    unsigned n = 0;
    while (n < budget && !cancelled()) ++n;
    const unsigned done = n / steps, tail = n % steps;
    auto i = p.index + done;
    uint32_t flags = 0;
    auto write_index = [&](uint32_t x) {
        std::atomic_thread_fence(std::memory_order_release);
        std::memcpy(p.counter, &x, sizeof(x));
    };
    auto set_dl = [&](uint8_t x) { regs[2] = (regs[2] & ~uint64_t{255}) | x; };
    if (done) {
        std::atomic_thread_fence(std::memory_order_release);
        for (unsigned j = 0; j < done; ++j) p.dst[j] = uint8_t(~p.src[j]);
        write_index(i);
        regs[0] = i;
        regs[1] = i - 1;
        set_dl(p.dst[done - 1]);
        flags = status(i, false, !(i & 15));
    }
    if (tail >= 1) regs[0] = i;
    if (tail >= 2) flags = status(i - p.bound, true, (i & 15) < (p.bound & 15));
    if (tail >= 4) regs[0] = p.source;
    if (tail >= 5) regs[1] = i;
    if (tail >= 6) regs[0] = p.src[done];
    if (tail >= 7) {
        regs[0] = ~uint32_t(regs[0]);
        flags = status(uint32_t(regs[0]));
    }
    if (tail >= 8) set_dl(uint8_t(regs[0]));
    if (tail >= 10) regs[0] = p.destination;
    if (tail >= 11) {
        std::atomic_thread_fence(std::memory_order_release);
        p.dst[done] = uint8_t(regs[2]);
    }
    if (tail >= 12) regs[0] = i;
    if (tail >= 13) flags = status(++regs[0], false, (i & 15) == 15);
    if (tail >= 14) write_index(i + 1);
    std::atomic_thread_fence(std::memory_order_acquire);
    return {n, offset[tail], flags, n < budget};
}
}
