#pragma once

#include "fex_invert.hpp"
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string_view>

namespace ps5::cpu::invert {
// Local opt-in only. A profile PC selects a candidate, never authorizes execution.
struct Bridge {
    enum Mode { profile, native, shadow } mode;
    uint64_t head{};
    bool pinned{};
    uint64_t chunks{}, iterations{}, charges{}, ticks{}, calls{}, fex_ticks{}, checks{}, partials{}, declines{};

    explicit Bridge(std::string_view name) {
        if (name == "profile") mode = profile;
        else if (name == "native") mode = native;
        else if (name == "shadow") mode = shadow;
        else throw std::invalid_argument("invalid_invert_mode");
        const auto* pc = std::getenv("PS5_FEX_INVERT_PC");
        if (!pc || !*pc) return;
        pinned = true;
        const auto* end = pc + std::strlen(pc);
        const auto result = std::from_chars(pc, end, head, 16);
        if (result.ec != std::errc{} || result.ptr != end || !head ||
            head >= (1ULL << 47) || (head & 4095) > 4096 - width)
            throw std::invalid_argument("invalid_invert_pc");
    }

    // Learn the last matching header at a normal checked return. Never
    // retain a host mapping. Revalidate the bytes in prepare/plan before
    // changing a slice or executing a single native instruction.
    bool candidate(uint64_t pc, const uint8_t* code) {
        if (head && pc - head < width) return true;
        if (pinned || *code != 0x48 || pc >= (1ULL << 47) || (pc & 4095) > 4096 - width ||
            code[1] != 0x63 || !match(code)) return false;
        head = pc;
        return true;
    }

    // Enter only at the header. At an interior resume, let checked FEX finish
    // that iteration first, without shifting the next deadline boundary.
    Plan prepare(FexMemory& memory, const uint8_t* code, uint64_t pc, const uint64_t* regs,
                 uint64_t& limit) {
        if (limit < steps) return {};
        const auto delta = pc - head;
        if (delta) {
            for (unsigned j = 1; j < steps; ++j) {
                if (delta != offset[j]) continue;
                if (limit >= steps + steps - j && match(code - delta))
                    limit = steps - j;
                break;
            }
            return {};
        }
        auto p = plan(memory, code, pc, regs, limit);
        if (!p.count) ++declines;
        return p;
    }

    void count(unsigned n) {
        ++chunks;
        iterations += n / steps;
        charges += n;
    }

    // The JIT owns all live effects. Scratch includes both permitted write
    // ranges and every source byte so a short return can be replayed privately.
    Plan live{};
    uint8_t input[lanes], before[lanes], expected[lanes], index[4];
    uint64_t original[16], regs[16], ymm[16][4];
    uint32_t mxcsr{}, prior_flags{};
    Result predicted{};

    void predict(unsigned n) {
        auto copy = live;
        copy.src = input;
        copy.dst = expected;
        copy.counter = index;
        std::memcpy(index, &live.index, 4);
        std::memcpy(expected, before, live.count);
        std::memcpy(regs, original, sizeof(regs));
        unsigned polls = 0;
        predicted = execute(copy, regs, [&] { return polls++ == n; });
    }

    void begin(Plan p, const auto& cpu, uint32_t flags) {
        live = p;
        std::memcpy(input, p.src, p.count);
        std::memcpy(before, p.dst, p.count);
        std::memcpy(original, cpu.gregs, sizeof(original));
        std::memcpy(ymm, cpu.xmm.sse.data, 256);
        std::memcpy(ymm[8], cpu.avx_high, 256);
        mxcsr = cpu.mxcsr;
        prior_flags = flags;
        predict(p.count * steps);
    }

    void verify(const auto& cpu, uint32_t flags, unsigned retired, bool interrupted) {
        if (retired != predicted.retired) {
            if (retired > predicted.retired || !interrupted)
                throw std::runtime_error("invert_shadow_retirement");
            ++partials;
            predict(retired);
        }
        const auto want = retired >= 2 ? predicted.flags : prior_flags;
        if (predicted.retired != retired || cpu.rip != head + predicted.advance ||
            std::memcmp(cpu.gregs, regs, sizeof(regs)) || ((flags ^ want) & 0x8d5) ||
            std::memcmp(ymm, cpu.xmm.sse.data, 256) || std::memcmp(ymm[8], cpu.avx_high, 256) ||
            mxcsr != cpu.mxcsr)
            throw std::runtime_error("invert_shadow_state");
        if (std::memcmp(input, live.src, live.count) || std::memcmp(expected, live.dst, live.count) ||
            std::memcmp(index, live.counter, 4))
            throw std::runtime_error("invert_shadow_memory");
        count(retired);
        ++checks;
        live = {};
    }

    void report(uint64_t sequence, uint64_t ns, uint64_t fex_ns) const {
        const char* label = mode == profile ? "profile" : mode == native ? "native" : "shadow";
        std::fprintf(stderr, "FEX_INVERT %llu %s %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
                     sequence, label, chunks, iterations, charges, ns, calls, fex_ns, checks, partials, declines);
    }
};
}
