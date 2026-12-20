#include "fexcore.hpp"
#include "fex_profile.hpp"
#include "fex_state.hpp"
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Config/Config.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <chrono>
#include <cfenv>
#include <bit>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <string_view>

namespace ps5::cpu {
namespace {
using namespace FEXCore;
uint64_t now() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}
struct ConfigLifetime {
    ConfigLifetime() {
        Config::Initialize();
        Config::Load();
        Config::Set(Config::CONFIG_IS64BIT_MODE, "1");
    }
    ~ConfigLifetime() { Config::Shutdown(); }
};

struct Hooks final : HLE::SyscallHandler {
    uint64_t base{}, length{};
    Hooks() { OSABI = HLE::SyscallOSABI::OS_GENERIC; }
    uint64_t HandleSyscall(Core::CpuStateFrame*, HLE::SyscallArguments*) override {
        std::terminate(); // Unreachable in the register-only grammar.
    }
    HLE::ExecutableRangeInfo QueryGuestExecutableRange(Core::InternalThreadState*, uint64_t) override {
        return {base, length, false};
    }
    std::optional<ExecutableFileSectionInfo> LookupExecutableFileSection(
            Core::InternalThreadState*, uint64_t) override { return {}; }
};

struct Fragment {
    alignas(64) uint8_t bytes[128]{};
    FexRegs regs{};
    uint8_t source[64]{};
    unsigned size{}, emitted{}, count{};
    bool entered{}, precompiled{};
};

// A positive length proves a complete instruction with no guest memory,
// segment, trap, PC-relative or control-flow operand. Never pass unchecked
// trailing bytes to FEX, including at the end of a guest page.
unsigned decode(const uint8_t* p, FexRegs& r) {
    unsigned i = 0;
    const bool vex = p[0] == 0xc4 || p[0] == 0xc5;
    unsigned ext = 0, control = 0;
    if (vex) {
        if (p[0] == 0xc4) {
            if ((p[1] & 31) != 1) return 0;
            ext = (~p[1] >> 5) & 7;
            control = p[2];
            i = 3;
        } else {
            ext = (~p[1] >> 5) & 4;
            control = p[1];
            i = 2;
        }
    } else if ((p[0] & 0xf0) == 0x40) ext = p[i++];
    const auto op = p[i++];
    const auto modrm = p[i++];
    if (modrm < 0xc0) return 0;
    const unsigned reg = 1u << (((modrm >> 3) & 7) | ((ext & 4) << 1));
    const unsigned rm = 1u << ((modrm & 7) | ((ext & 1) << 3));
    if (vex) {
        if (op == 0x57 && !(control & 7)) {
            r.vread |= (rm | (1u << ((~control >> 3) & 15))) & ~r.vwrite;
            r.vwrite |= reg;
        } else if ((control & 127) == 0x79 && op == 0x6e) {
            r.read |= rm & ~r.write;
            r.vwrite |= reg;
        } else if ((control & 127) == 0x79 && op == 0x7e) {
            r.vread |= reg & ~r.vwrite;
            r.write |= rm;
        } else return 0;
    } else {
        switch (op) {
        case 0x89: case 0x8b:
            r.read |= (op == 0x89 ? reg : rm) & ~r.write;
            r.write |= op == 0x89 ? rm : reg;
            break;
        case 0x01: case 0x03: case 0x09: case 0x0b: case 0x21: case 0x23:
        case 0x29: case 0x2b: case 0x31: case 0x33: case 0x39: case 0x3b: case 0x85:
            r.read |= (reg | rm) & ~r.write;
            if (op < 0x39) r.write |= (op & 2) ? reg : rm;
            r.flags = true;
            r.logical = op == 0x09 || op == 0x0b || op == 0x21 || op == 0x23 ||
                        op == 0x31 || op == 0x33 || op == 0x85;
            break;
        default: return 0;
        }
    }
    return i;
}
// All admitted operations are non-faulting, write complete registers and
// have no flags input. Work backwards from an exit where every register
// and arithmetic flag is observable. Keep the original byte range for
// identity, stop checks and instruction accounting.
void optimize(Fragment& b) {
    struct Op { unsigned offset, size; FexRegs regs; };
    std::array<Op, 32> ops{};
    unsigned n = 0;
    for (unsigned i = 0; i < b.size;) {
        auto& op = ops[n++];
        op.offset = i;
        op.size = decode(b.source + i, op.regs);
        if (!op.size) throw std::logic_error("fex_plan_decode");
        if (b.source[i + op.size - 2] == 0x57 && std::has_single_bit(op.regs.vread))
            op.regs.vread = 0; // VXORPS with identical sources
        i += op.size;
    }
    uint16_t live = 0xffff, vlive = 0xffff;
    bool flags = true;
    for (unsigned i = n; i--;) {
        auto& op = ops[i];
        const auto& r = op.regs;
        if (!(r.write & live) && !(r.vwrite & vlive) && !(r.flags && flags)) {
            op.size = 0;
            continue;
        }
        live = (live & ~r.write) | r.read;
        vlive = (vlive & ~r.vwrite) | r.vread;
        if (r.flags) flags = false;
    }
    b.emitted = 0;
    b.regs = {};
    for (unsigned i = 0; i < n; ++i) {
        auto& op = ops[i];
        if (!op.size) continue;
        std::memcpy(b.bytes + b.emitted, b.source + op.offset, op.size);
        b.emitted += op.size;
        const auto& r = op.regs;
        b.regs.read |= r.read & ~b.regs.write;
        b.regs.vread |= r.vread & ~b.regs.vwrite;
        b.regs.write |= r.write;
        b.regs.vwrite |= r.vwrite;
        if (r.flags) {
            b.regs.flags = true;
            b.regs.logical = r.logical;
        }
    }
}

}

struct FexExecutor::Impl {
    FexMemory& memory;
    SignalDelegator signals;
    Hooks hooks;
    fextl::unique_ptr<Context::Context> ctx;
    Core::InternalThreadState* thread{};
    std::array<Fragment, 4096> pool{};
    std::unordered_map<std::string_view, Fragment*> intern;
    struct Slot { uint64_t pc{}; Fragment* block{}; unsigned visits{}; };
    std::array<Slot, 65536> slots{};
    uint64_t used{}, hits{}, native{}, calls{}, total{}, dispatches{}, fallback{}, elapsed{},
             start{}, before{}, native_ns{}, cold_ns{}, budgets{}, callbacks{}, rejected{}, short_span{};
    bool aot{}, prepared{};
    FexProfile profile;
    uint64_t compiled{}, precompiled_insns{};
    Fragment* plan(uint64_t pc) {
        Fragment* block{};
        Fragment b{};
        const unsigned span = std::min<uint64_t>(64, 4096 - (pc & 4095));
        auto* src = memory.lookup(pc, span, 1);
        if (!src || !memory.immutable(pc, span)) return nullptr;
        while (b.size + 5 <= span) {
            auto n = decode(src + b.size, b.regs);
            if (!n) break;
            b.size += n;
            ++b.count;
        }
        if (!b.count) return nullptr;
        std::memcpy(b.bytes, src, b.size);
        std::memcpy(b.source, src, b.size);
        b.emitted = b.size;
        if (aot) optimize(b);
        b.bytes[b.emitted] = 0xcc;
        // Copied register operations are independent of guest RIP. Share
        // translations across aliases and collisions without recycling a
        // host address that FEX may still have cached.
        auto key = [](const Fragment& f) {
            return std::string_view(reinterpret_cast<const char*>(f.source), f.size);
        };
        if (auto it = intern.find(key(b)); it != intern.end()) block = it->second;
        else {
            if (used == pool.size()) return nullptr;
            block = &pool[used++];
            *block = b;
            intern.emplace(key(*block), block);
        }
        return block;
    }
    template<class Stop> void precompile(Stop stop) {
        prepared = true;
        const auto start_time = now();
        auto entries = profile.load(memory, stop);
        fenv_t saved;
        fegetenv(&saved);
        auto seed = [&](uint64_t pc) {
            auto* block = plan(pc);
            if (!block) return;
            slots[(pc ^ (pc >> 16)) % slots.size()] = {pc, block};
            if (block->precompiled) return;
            hooks.base = reinterpret_cast<uint64_t>(block->bytes);
            hooks.length = block->emitted + 1;
            ctx->CompileRIP(thread, hooks.base);
            block->entered = block->precompiled = true;
            ++compiled;
        };
        for (auto pc : entries) {
            if (stop()) break;
            seed(pc);
        }
        // Bound speculative work on the first launch. A candidate is never
        // executed unless a real dispatch reaches its exact start address.
        if (entries.empty()) memory.executable_regions([&](uint64_t base, auto bytes) {
            for (size_t i = 0; i < bytes.size() && compiled < 512; ++i) {
                if (!(i & 4095) && stop()) break;
                if (bytes[i] == 0xc4 || bytes[i] == 0xc5) seed(base + i);
            }
        });
        fesetenv(&saved);
        std::fprintf(stderr, "FEX_PRECOMPILE entries=%zu compiled=%llu ns=%llu\n",
                     entries.size(), compiled, now() - start_time);
    }
    void persist() {
        std::vector<std::pair<unsigned, uint64_t>> ranked;
        for (auto& slot : slots)
            if (slot.block && slot.visits) ranked.emplace_back(slot.visits, slot.pc);
        std::sort(ranked.rbegin(), ranked.rend());
        FexProfile::Entries entries;
        for (auto [visits, pc] : ranked) entries.push_back(pc);
        profile.save(entries);
    }
    explicit Impl(FexMemory& m, bool ahead) : memory(m), aot(ahead) {
        static ConfigLifetime config;
        HostFeatures features{};
        features.SupportsAVX = true;
        ctx = Context::Context::CreateNewContext(features);
        ctx->SetSignalDelegator(&signals);
        ctx->SetSyscallHandler(&hooks);
        if (!ctx->InitCore()) throw std::runtime_error("fex_init");
        thread = ctx->CreateThread(0, 0);
        if (!thread) throw std::runtime_error("fex_thread");
        auto& frame = *thread->CurrentFrame;
        auto& s = frame.State;
        s.cs_idx = 0x33;
        s.segment_arrays[0] = s.private_gdt;
        s.private_gdt[6].L = 1;
        frame.Pointers.GuestSignal_SIGTRAP = frame.Pointers.ThreadStopHandlerSpillSRA;
        frame.Pointers.GuestSignal_SIGILL = frame.Pointers.ThreadStopHandlerSpillSRA;
        frame.Pointers.GuestSignal_SIGSEGV = frame.Pointers.ThreadStopHandlerSpillSRA;
    }
    ~Impl() {
        if (prepared) {
            try { persist(); } catch (...) { std::fprintf(stderr, "FEX_PROFILE save_failed\n"); }
            std::fprintf(stderr, "FEX_AOT instructions=%llu\n", precompiled_insns);
        }
        ctx->DestroyThread(thread);
        std::fprintf(stderr, "FEX_STATS {\"native_instructions\":%llu,\"fallback_instructions\":%llu,"
            "\"fallback_calls\":%llu,\"fallback_ns\":%llu,\"dispatches\":%llu,\"native_calls\":%llu,"
            "\"native_ns\":%llu,\"cold_ns\":%llu,\"fragments\":%llu,\"hits\":%llu,\"budget_exits\":%llu,"
            "\"callbacks\":%llu,\"unsupported_or_cold\":%llu,\"boundary\":%llu}\n",
            native, total - native, fallback, elapsed - native_ns, dispatches, calls, native_ns,
            cold_ns, used, hits, budgets, callbacks, rejected, short_span);
    }
};

FexExecutor::FexExecutor(FexMemory& mem, bool aot) : impl(std::make_unique<Impl>(mem, aot)) {}
FexExecutor::~FexExecutor() = default;
void FexExecutor::frame(uint64_t sequence) {
    auto& x = *impl;
    std::fprintf(stderr, "FEX_FRAME %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
        sequence, x.total, x.native, x.calls, x.native_ns, x.fallback, x.elapsed - x.native_ns,
        x.dispatches, x.budgets, x.callbacks, x.used, x.hits, x.cold_ns, x.rejected, x.short_span,
        clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID), x.precompiled_insns);
}
bool FexExecutor::prepare(uint8_t& cancelled, std::chrono::steady_clock::time_point limit) {
    if (!impl->aot || impl->prepared) return false;
    impl->precompile([&] {
        return std::atomic_ref(cancelled).load() || std::chrono::steady_clock::now() >= limit;
    });
    return true;
}
void FexExecutor::begin() {
    impl->before = impl->native;
    impl->start = now();
}
void FexExecutor::end(uint64_t charged, bool budget) {
    auto& x = *impl;
    x.elapsed += now() - x.start;
    ++x.dispatches;
    x.total += charged;
    x.fallback += charged > x.native - x.before;
    x.budgets += budget;
}

bool FexExecutor::execute(uc_engine* uc, uint64_t pc, uint64_t& remaining, uint64_t stop, uint64_t service) {
    auto& x = *impl;
    ++x.callbacks;
    auto& slot = x.slots[(pc ^ (pc >> 16)) % x.slots.size()];
    if (slot.pc != pc) slot = {pc};
    auto* block = slot.block;
    if (block) {
        auto* src = x.memory.lookup(pc, block->size, 1);
        if (!src || std::memcmp(src, block->source, block->size)) {
            slot = {pc};
            return false;
        }
    } else {
        ++x.rejected;
        if (x.used >= 64 && ++slot.visits != 8) return false;
        block = x.plan(pc);
        if (!block) return false;
        slot.block = block;
        slot.visits = 0;
        --x.rejected;
    }
    uint32_t flags{};
    if (uc_reg_read(uc, UC_X86_REG_EFLAGS, &flags) != UC_ERR_OK || (flags & 0x100) ||
        stop - pc < block->size || service - pc < block->size ||
        (block->count > 1 && block->count > (remaining & 1023))) {
        ++x.short_span;
        return false;
    }
    const auto started = now();
    auto& frame = *x.thread->CurrentFrame;
    x.hooks.base = frame.State.rip = reinterpret_cast<uint64_t>(block->bytes);
    x.hooks.length = block->emitted + 1;
    frame.SynchronousFaultData = {};
    if (!transfer(uc, *x.ctx, x.thread, block->regs, true)) throw std::runtime_error("fex_import");
    fenv_t saved;
    fegetenv(&saved);
    x.ctx->ExecuteThread(x.thread);
    fesetenv(&saved);
    uint64_t next = pc + block->size;
    if (frame.SynchronousFaultData.TrapNo != 3 || frame.State.rip != x.hooks.base + x.hooks.length ||
        !transfer(uc, *x.ctx, x.thread, block->regs, false) ||
        uc_reg_write(uc, UC_X86_REG_RIP, &next) != UC_ERR_OK) throw std::runtime_error("fex_exit");
    remaining -= block->count - 1;
    if (x.aot) {
        ++slot.visits;
        if (block->precompiled) x.precompiled_insns += block->count;
    }
    x.native += block->count;
    ++x.calls;
    auto duration = now() - started;
    x.native_ns += duration;
    if (block->entered) ++x.hits;
    else {
        block->entered = true;
        x.cold_ns += duration;
    }
    return true;
}
}
