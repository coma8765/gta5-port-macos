#pragma once

#include "arm_native.hpp"
#include "native_service_text.hpp"
#include <atomic>
#include <cstdio>
#include <ctime>
#include <cstring>

namespace ps5::cpu::cold {
struct AccessStats {
    uint64_t proofs{}, reuse{}, slow{}, unaligned{}, mapping_ns{}, calls{}, declined{}, pending{};
};

// Only the existing cold trace collects this ledger. A proof probes the
// epoch-checked window. Only a refill enters the backing/rights lookup.
struct GrantTrace {
    enum Source { scalar, vector, stack, service, count };
    struct Counts {
        uint64_t reuse{}, proofs{}, refills{}, denied{}, grants{};
    };
    std::array<Counts,count> by_source{};
    uint64_t stack_guard{}, vector_guard{}, unaligned{}, slots{}, slot_fills{}, slot_denied{},
             handoffs{}, revoked{};

    void report(uint64_t frame) const {
        const auto& [a,v,s,h]=by_source;
        std::fprintf(stderr,"ARM_COLD_GRANTS frame=%llu "
                     "scalar_reuse=%llu scalar_proofs=%llu scalar_refills=%llu scalar_denied=%llu scalar_grants=%llu "
                     "vector_reuse=%llu vector_proofs=%llu vector_refills=%llu vector_denied=%llu vector_grants=%llu "
                     "stack_reuse=%llu stack_proofs=%llu stack_refills=%llu stack_denied=%llu stack_grants=%llu "
                     "service_reuse=%llu service_proofs=%llu service_refills=%llu service_denied=%llu service_grants=%llu "
                     "stack_guard=%llu vector_guard=%llu unaligned=%llu slots=%llu slot_fills=%llu slot_denied=%llu "
                     "handoffs=%llu revoked=%llu\n",frame,
                     a.reuse,a.proofs,a.refills,a.denied,a.grants,
                     v.reuse,v.proofs,v.refills,v.denied,v.grants,
                     s.reuse,s.proofs,s.refills,s.denied,s.grants,
                     h.reuse,h.proofs,h.refills,h.denied,h.grants,
                     stack_guard,vector_guard,unaligned,slots,slot_fills,slot_denied,handoffs,revoked);
    }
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
    GrantTrace* trace;

public:
    Access(FexMemory& memory, arm_native::WindowCache& windows, AccessStats& stats,
           GrantTrace* trace=nullptr)
        : memory(memory), windows(windows), stats(stats), trace(trace) {}

    uint8_t* resolve(uint64_t address, unsigned width, bool write,
                     GrantTrace::Source source=GrantTrace::scalar) {
        // Keep the untraced resolver independent of the ledger.
        if (trace) [[unlikely]] return query<true>(address,width,write,source);
        return query<false>(address,width,write,source);
    }

private:
    template<bool Collect>
    uint8_t* query(uint64_t address, unsigned width, bool write, GrantTrace::Source source) {
        auto& grant = grants[(address >> 12) % grants.size()];
        const auto offset = address - grant.base;
        if (width && width <= grant.bytes && offset <= grant.bytes - width) {
            if constexpr (Collect) ++trace->by_source[source].reuse;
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
        auto* refills=Collect ? &trace->by_source[source].refills : nullptr;
        auto& window = windows.select(address);
        auto* p = write ? window.access<true>(memory, address, width, refills)
                        : window.access<false>(memory, address, width, refills);
        if constexpr (Collect) {
            ++trace->by_source[source].proofs;
            trace->by_source[source].denied+=!p;
        }
        if (p) window.borrow_writable(memory, [&](uint64_t base, uint64_t bytes, uint8_t* host) {
            grant = {base, bytes, host};
            if constexpr (Collect) ++trace->by_source[source].grants;
        });
#ifdef PS5_ARM_MEMORY_STATS
        stats.mapping_ns += clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - start;
        if (!p) ++stats.slow;
#endif
        return p;
    }

public:
    // LDAR/STLR need natural alignment. Copy only after a full-width grant,
    // including the second page. Keep the load/acquire and release/store order.
    void unaligned(uint8_t* p, uint64_t& reg, unsigned width, bool write) {
        if (trace) ++trace->unaligned;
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
        // The import slot uses the ordinary data TLB, outside WindowCache.
        auto word = memory.ordinary_read(slot, 8, trace ? &trace->slot_fills : nullptr);
        if (trace) {
            ++trace->slots;
            trace->slot_denied+=!word;
        }
        if (!word) return false;
        uint64_t trap;
        std::memcpy(&trap, word, 8);
        if (!trap || trap >= limit-1 || trap == stop || trap+1 == stop ||
            !memory.text(trap) || *memory.text(trap) != 0xcc) return false;
        auto* stack = resolve(rsp-8, 8, true, GrantTrace::service);
        if (!stack) return false;

        // Commit the two guest instructions. A declined helper resumes at
        // INT3 with the pushed return intact. Never repeat the CALL store.
        start();
        std::atomic_thread_fence(std::memory_order_release);
        std::memcpy(stack, &ret, 8);
        bank.gpr[4] = rsp-8;
        bank.pc = trap;
        bank.left -= 2;
        if (trace) {
            ++trace->handoffs;
            for (const auto& grant:grants) trace->revoked+=grant.bytes!=0;
        }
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
