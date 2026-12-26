#pragma once
#include "fex_memory.hpp"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <unordered_map>

namespace ps5::cpu::aot {
constexpr uint64_t mask(unsigned bits) { return UINT64_MAX >> (64 - bits); }
constexpr uint64_t sext(uint64_t v, unsigned bits) {
    const auto sign = uint64_t{1} << (bits - 1);
    return ((v & mask(bits)) ^ sign) - sign;
}

// Shadow writes never change guest memory. Keep the original bytes so a
// shortened ExecuteThread return can be predicted again after publication.
struct Snapshot {
    struct Cell { uint8_t before, after; };
    std::unordered_map<uint64_t, Cell> writes;
    void reset() {
        for (auto& [addr, byte] : writes) byte.after = byte.before;
    }
};

struct Machine {
    FexMemory& memory;
    uint64_t* r;
    uint64_t pc, left, stop, service;
    uint32_t flags;
    uint8_t* cancel;
    Snapshot* scratch;
    uint64_t calls{}, returns{};

    bool ready() const {
        return left && pc != stop && pc != service &&
            (!cancel || !std::atomic_ref(*cancel).load(std::memory_order_relaxed));
    }
    void retire(uint64_t next) { pc = next; --left; }

    static bool valid(uint64_t addr, unsigned size) {
        return addr < (1ULL << 47) && size && size <= 8 && size <= 4096 - addr % 4096;
    }
    bool read(uint64_t addr, unsigned size, uint64_t& value) const {
        if (!valid(addr, size)) return false;
        const auto* p = memory.ordinary_read(addr, size);
        if (!p) return false;
        value = 0;
        std::memcpy(&value, p, size);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (scratch) {
            for (unsigned i = 0; i < size; ++i) {
                auto it = scratch->writes.find(addr + i);
                if (it != scratch->writes.end())
                    reinterpret_cast<uint8_t*>(&value)[i] = it->second.after;
            }
        }
        return true;
    }
    bool write(uint64_t addr, unsigned size, uint64_t value) const {
        if (!valid(addr, size)) return false;
        auto* p = memory.lookup(addr, size, 6);
        if (!p) return false;
        if (scratch) {
            for (unsigned i = 0; i < size; ++i) {
                auto it = scratch->writes.try_emplace(addr + i, Snapshot::Cell{p[i], p[i]}).first;
                it->second.after = uint8_t(value >> (8*i));
            }
        } else {
            std::atomic_thread_fence(std::memory_order_release);
            std::memcpy(p, &value, size);
        }
        return true;
    }

    uint64_t logic(uint64_t value, unsigned bits) {
        value &= mask(bits);
        flags = (flags & ~0x8d5u) | (value ? 0 : 64) |
                (std::popcount(uint8_t(value)) % 2 ? 0 : 4) | ((value >> (bits-1)) << 7);
        return value;
    }
    uint64_t add(uint64_t a, uint64_t b, unsigned bits, bool sub = false, bool keepCarry = false) {
        a &= mask(bits);
        b &= mask(bits);
        const auto carry = flags & 1;
        const auto v = logic(sub ? a-b : a+b, bits);
        const auto overflow = (sub ? a^b : ~(a^b)) & (a^v);
        flags |= (keepCarry ? carry : (sub ? a<b : v<a)) | ((a^b^v) & 16) |
                 (((overflow >> (bits-1)) & 1) << 11);
        return v;
    }
    bool cond(unsigned cc) const {
        const bool cf = flags & 1, zf = flags & 64, sf = flags & 128, of = flags & 2048;
        const bool tests[] = {of, cf, zf, cf || zf, sf, bool(flags & 4), sf != of, zf || (sf != of)};
        return tests[cc >> 1] != bool(cc & 1);
    }
};

struct Span { uint64_t pc; std::span<const uint8_t> bytes; };
struct Region { std::span<const Span> spans; void (*run)(Machine&); };
struct Entry { uint64_t pc; unsigned index; };
#include PS5_FEX_STATIC_HEADER

class Bridge {
    // A collision only costs a search. Neither a PC nor a cache hit is authority
    // to execute. Validate every immutable span on each bounded invocation.
    std::array<const Entry*, 4096> cache{};
    Snapshot snapshot;
    const Region* pending{};
    uint64_t initial[16], predicted[16];
    uint32_t originalFlags{};
    uint64_t start{}, expected{}, next{}, linkedCalls{}, linkedReturns{};
    uint32_t expectedFlags{};

    void predict(FexMemory& memory, uint64_t limit, uint64_t stop, uint64_t service) {
        std::memcpy(predicted, initial, sizeof(initial));
        Machine m{memory, predicted, start, limit, stop, service, originalFlags, nullptr, &snapshot};
        pending->run(m);
        next = m.pc;
        expected = limit - m.left;
        expectedFlags = m.flags;
        linkedCalls = m.calls;
        linkedReturns = m.returns;
    }
    void count(uint64_t retired, uint64_t c, uint64_t r) {
        ++chunks;
        charges += retired;
        calls += c;
        returns += r;
    }
public:
    const bool shadow;
    uint64_t ticks{}, chunks{}, charges{}, calls{}, returns{}, checks{}, partials{}, declines{};
    explicit Bridge(std::string_view mode) : shadow(mode == "shadow") {
        if (!shadow && mode != "native") throw std::invalid_argument("invalid_static_mode");
        for (const auto& e : entries) cache[e.pc % cache.size()] = &e;
    }
    const Region* find(FexMemory& memory, uint64_t pc) {
        auto& hit = cache[pc % cache.size()];
        if (!hit) return nullptr;
        if (hit->pc != pc) {
            auto it = std::lower_bound(std::begin(entries), std::end(entries), pc,
                [](const Entry& e, uint64_t key) { return e.pc < key; });
            if (it == std::end(entries) || it->pc != pc) return nullptr;
            hit = it;
        }
        const auto& region = regions[hit->index];
        for (auto [addr, code] : region.spans) {
            while (!code.empty()) {
                const auto n = std::min<size_t>(4096 - addr % 4096, code.size());
                auto* bytes = memory.text(addr);
                if (!bytes || std::memcmp(bytes, code.data(), n)) {
                    ++declines;
                    return nullptr;
                }
                addr += n;
                code = code.subspan(n);
            }
        }
        return &region;
    }
    uint64_t execute(const Region& region, FexMemory& memory, uint64_t* regs, uint32_t& flags,
                     uint64_t& pc, uint64_t limit, uint64_t stop, uint64_t service, uint8_t& cancel) {
        if (shadow) {
            std::memcpy(initial, regs, sizeof(initial));
            originalFlags = flags;
            start = pc;
            pending = &region;
            snapshot.writes.clear();
            predict(memory, limit, stop, service);
            if (expected) return expected;
            pending = nullptr;
        } else {
            Machine m{memory, regs, pc, limit, stop, service, flags, &cancel, nullptr};
            region.run(m);
            if (m.left != limit) {
                pc = m.pc;
                flags = m.flags;
                count(limit-m.left, m.calls, m.returns);
                return limit-m.left;
            }
        }
        ++declines;
        return 0;
    }
    bool verifying() const { return pending != nullptr; }
    void verify(FexMemory& memory, uint64_t retired, uint64_t pc, const uint64_t* regs, uint32_t flags,
                uint64_t stop, uint64_t service, bool interrupted) {
        const bool shortened = retired < expected;
        if (shortened && interrupted) {
            snapshot.reset();
            predict(memory, retired, stop, service);
        }
        if (expected != retired) throw std::runtime_error("static_shadow_retired");
        if (pc != next) throw std::runtime_error("static_shadow_pc");
        if (std::memcmp(predicted, regs, sizeof(predicted))) throw std::runtime_error("static_shadow_gprs");
        if ((expectedFlags ^ flags) & 0x8d5) throw std::runtime_error("static_shadow_flags");
        for (auto [addr, cell] : snapshot.writes) {
            auto* byte = memory.ordinary_read(addr, 1);
            if (!byte || *byte != cell.after) throw std::runtime_error("static_shadow_memory");
        }
        if (retired) {
            count(retired, linkedCalls, linkedReturns);
            ++checks;
            partials += shortened;
        }
        pending = nullptr;
    }
    void report(uint64_t seq, uint64_t ns) const {
        std::fprintf(stderr, "FEX_STATIC %llu %s %llu %llu %llu %llu %llu %llu %llu %llu\n",
                     seq, shadow ? "shadow" : "native", chunks, charges, calls, returns, checks,
                     partials, declines, ns);
    }
};
}
