#pragma once

#include "arm_native.hpp"
#include "native_service_text.hpp"
#include <atomic>
#include <ctime>
#include <cstring>

namespace ps5::cpu::cold {
struct AccessStats {
    uint64_t proofs{}, reuse{}, slow{}, unaligned{}, mapping_ns{}, calls{}, declined{}, pending{};
};

// One exclusive run. A writable window proves the entire extent, not just a
// previously observed address. Revoke before lending the owner to a helper.
// Only the epoch-checked WindowCache can outlive this scope.
class Access {
    FexMemory& memory;
    arm_native::WindowCache& windows;
    struct Grant { uint64_t base{}, bytes{}; uint8_t* host{}; };
    std::array<Grant, 4> grants{};
    AccessStats& stats;

public:
    Access(FexMemory& memory, arm_native::WindowCache& windows, AccessStats& stats)
        : memory(memory), windows(windows), stats(stats) {}

    uint8_t* resolve(uint64_t address, unsigned width, bool write) {
        auto& grant = grants[(address >> 12) % grants.size()];
        const auto offset = address - grant.base;
        if (width && width <= grant.bytes && offset <= grant.bytes - width) {
#ifdef PS5_ARM_MEMORY_STATS
            ++stats.reuse;
#endif
            assert(memory.check_direct(address, width, write) == grant.host + offset);
            return grant.host + offset;
        }
#ifdef PS5_ARM_MEMORY_STATS
        const auto start = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        ++stats.proofs;
#endif
        auto& window = windows.select(address);
        auto* p = write ? window.access<true>(memory, address, width)
                        : window.access<false>(memory, address, width);
        if (p) window.borrow_writable(memory, [&](uint64_t base, uint64_t bytes, uint8_t* host) {
            grant = {base, bytes, host};
        });
#ifdef PS5_ARM_MEMORY_STATS
        stats.mapping_ns += clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - start;
        if (!p) ++stats.slow;
#endif
        return p;
    }

    // LDAR/STLR need natural alignment. Copy only after a full-width grant,
    // including the second page. Keep the load/acquire and release/store order.
    void unaligned(uint8_t* p, uint64_t& reg, unsigned width, bool write) {
#ifdef PS5_ARM_MEMORY_STATS
        ++stats.unaligned;
#endif
        if (write) {
            std::atomic_thread_fence(std::memory_order_release);
            std::memcpy(p, &reg, width);
        } else {
            // A 16-bit MOV replaces only the low word. A 32-bit load
            // must still clear the upper half before any sign extension.
            if (width != 2) reg = 0;
            std::memcpy(&reg, p, width);
            std::atomic_thread_fence(std::memory_order_acquire);
        }
    }

    // Recognize only a direct CALL to a canonical RIP-relative PLT JMP.
    // This is a candidate edge. Only invoke_scalar and the runtime's live
    // import policy can bind it to a host helper. No decision is cached.
    template<class Start>
    bool service(arm_native::Bank& bank, arm_native::ScalarRun& run, uint64_t stop, Start start) {
        constexpr auto limit = uint64_t{1} << 47;
        const auto pc = bank.pc;
        const auto rsp = bank.gpr[4];
        if (bank.left < 3 || !bank.fp_enabled || !bank.lo || run.fs != bank.tls ||
            run.calls.completed >= run.calls.max_calls || run.calls.cancel.stop_requested() ||
            pc >= limit-5 || stop-pc < 5 || !rsp || rsp >= limit || (rsp & 15)) return false;
        auto call = memory.text(pc);
        if (!call || *call != 0xe8 || !memory.immutable(pc, 5)) return false;
        auto relative = [](const uint8_t* field, uint64_t next) {
            int32_t delta;
            std::memcpy(&delta, field, 4);
            return next + delta;
        };
        const auto ret = pc+5;
        const auto plt = relative(call+1, ret);
        if (!plt || plt >= limit-6 || stop-plt < 6 || !memory.immutable(plt, 6)) return false;
        auto jump = memory.text(plt);
        if (!jump || jump[0] != 0xff || jump[1] != 0x25) return false;
        const auto slot = relative(jump+2, plt+6);
        if (!slot || slot > limit-8 || (slot < rsp && slot+8 > rsp-8)) return false;
        auto word = memory.ordinary_read(slot, 8);
        if (!word) return false;
        uint64_t trap;
        std::memcpy(&trap, word, 8);
        if (!trap || trap >= limit-1 || trap == stop || trap+1 == stop ||
            !memory.text(trap) || *memory.text(trap) != 0xcc) return false;
        auto* stack = resolve(rsp-8, 8, true);
        if (!stack) return false;

        // Commit the two guest instructions. A declined helper resumes at
        // INT3 with the pushed return intact. Never repeat the CALL store.
        start();
        std::atomic_thread_fence(std::memory_order_release);
        std::memcpy(stack, &ret, 8);
        bank.gpr[4] = rsp-8;
        bank.pc = trap;
        bank.left -= 2;
        grants = {};
        if (!run.invoke(run, plt, slot, trap, rsp-8, static_cast<uint8_t*>(bank.lo))) {
            ++stats.declined;
            return true;
        }
        ++stats.calls;
        bank.dirty |= 1;
        if (run.calls.pending_ret) {
            ++stats.pending;
            bank.pc = trap+1; // Helper committed. The live C3 is still pending.
            return true;
        }
        bank.gpr[4] = rsp;
        bank.pc = run.target;
        ++run.calls.completed;
        run.closed += run.quantum - bank.left + 1;
        bank.left = run.quantum;
        return true;
    }
};
}
