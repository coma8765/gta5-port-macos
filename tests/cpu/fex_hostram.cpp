#include "../../src/cpu/fex_memory.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <stdexcept>
#include <string_view>
#include <tuple>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
using Word = std::array<uint8_t, 8>;
constexpr uint64_t code = 0x180000, store = code + 16, copy = code + 32, interleave = code + 48;
constexpr uint64_t base = 0x100010000, span = 65536, page = 4096;
constexpr uint64_t alias = base + 16 * span, split = alias + span, high = base + (1ull << 32);
constexpr uint64_t slot = base + 256, old = 0x1020304050607080ULL, fresh = 0xfedcba9876543210ULL;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

void rollback() {
    FexMemory m;
    check(m.enable_host_ram() != 0, "host windows unavailable");
    auto* bytes = m.map(base, span, 6);
    check(m.host_window_count() == 1 && m.lookup(slot, 8, 6) == bytes + 256, "warm mapping");
    m.discard_unpublished(base, span);
    check(!m.host_window_count() && !m.lookup(slot, 8, 4), "discarded span");
    auto* text = m.map(base, span, 5);
    check(!m.host_window_count() && !m.lookup(slot, 8, 2) && m.lookup(slot, 8, 4) == text + 256, "stale span after remap");
}

void put(Engine& cpu, uint64_t address, uint64_t value) {
    cpu.write(address, std::bit_cast<Word>(value));
}

uint64_t get(Engine& cpu, uint64_t address) {
    Word bytes;
    cpu.read(address, bytes);
    return std::bit_cast<uint64_t>(bytes);
}
}

int main() try {
    rollback();
    auto ref = unicorn(), jit = fexcore();
    for (auto* cpu : {ref.get(), jit.get()}) {
        cpu->map(code, span, 5);
        cpu->write(code, std::array<uint8_t,4>{0x48,0x8b,7,0xcc});  // mov rax,[rdi]
        cpu->write(store, std::array<uint8_t,4>{0x48,0x89,7,0xcc}); // mov [rdi],rax
        cpu->write(copy, std::array<uint8_t,7>{0x48,0x8b,7,0x48,0x89,6,0xcc});
        // A -> B -> A. The B read collides with A in the ordinary 4 KiB TLB.
        cpu->write(interleave, std::array<uint8_t,10>{0x48,0x8b,7, 0x48,0x8b,0x16, 0x48,0x8b,0x0f, 0xcc});
        cpu->map(base, span, 6);
        cpu->protect_data(base, span, 6);
        cpu->map(alias, page, 6);
        // Adjacent allocations must not form a single 64 KiB host window.
        cpu->map(split, span / 2, 6);
        cpu->map(split + span / 2, span / 2, 6);
        put(*cpu, slot, old);
        put(*cpu, alias + 256, fresh);
    }
    unsigned seq = 0;
    auto step = [&](unsigned a, unsigned b, unsigned budget, Reason expected) {
        const auto limit = std::chrono::steady_clock::now()+3s;
        const auto x = ref->run(a, budget, limit);
        jit->profile_frame(seq++);
        const auto y = jit->run(b, budget, limit);
        jit->profile_frame(seq++);
        check(x.reason == expected && state(x) == state(y), "host RAM exit mismatch");
        return y;
    };
    auto access = [&](uint64_t pc, uint64_t at, uint64_t value = 0, Reason expected = Reason::service) {
        const Registers r{.rip=pc, .rax=value, .rdi=at};
        auto e = step(ref->create(r), jit->create(r), 16, expected);
        if (expected == Reason::service) {
            check(e.trap_pc == pc+3, "unexpected service");
            if (pc == store) check(get(*jit, at) == value && get(*ref, at) == value, "host RAM write");
        }
        return e;
    };
    for (unsigned i = 0; i < 3; ++i) {
        for (auto at : {slot, base + page - 8, base + page - 4, base + 2*page,
                        base + span - 8, alias + 256, split + span/2 - 4, split + span - 8}) {
            access(store, at, at+i);
            check(access(code, at).state.rax == at+i, "host RAM read");
        }
    }
    const Registers aba{.rip=interleave, .rdi=slot, .rsi=alias+256};
    for (unsigned i = 0; i < 3; ++i) {
        auto e = step(ref->create(aba), jit->create(aba), 16, Reason::service);
        check(e.state.rax == get(*jit, slot) && e.state.rcx == e.state.rax &&
              e.state.rdx == get(*jit, alias+256), "stale interleaved pointer");
    }
    access(code, code);
    access(store, code, fresh, Reason::fault);
    access(code, base + span - 4, 0, Reason::fault);
    access(code, base + span, 0, Reason::fault);
    // Split execution between load and store, invalidate the destination
    // while paused, fault and then retry at precisely the same guest PC.
    const auto dest = base + span/2;
    const Registers r{.rip=copy, .rdi=slot, .rsi=dest};
    const auto a = ref->create(r), b = jit->create(r);
    auto stop = step(a, b, 1, Reason::budget);
    check(stop.state.rip == copy+3 && stop.state.rax == get(*jit, slot), "cut after load");
    for (auto* cpu : {ref.get(), jit.get()}) cpu->protect_data(dest, 16384, 4);
    auto fault = step(a, b, 16, Reason::fault);
    check(fault.state.rip == copy+3 && fault.fault_address == dest && !get(*jit, dest), "stale permission");
    access(code, dest);
    access(store, slot, fresh);
    for (auto* cpu : {ref.get(), jit.get()}) cpu->protect_data(dest, 16384, 6);
    step(a, b, 16, Reason::service);
    check(get(*jit, dest) == stop.state.rax && get(*ref, dest) == stop.state.rax, "retry store");

    unsigned joins = 0;
    for (auto* cpu : {ref.get(), jit.get()}) {
        check(cpu->defer_gpu_writes(std::array{GpuWriteRange{slot+7, 1}}, [&, cpu] {
            ++joins;
            put(*cpu, slot, old);
        }), "GPU fence rejected");
    }
    access(code, dest);
    check(!joins, "premature GPU publication");
    check(access(code, slot).state.rax == old && joins == 2, "missed GPU publication");
    access(store, slot, fresh);
    check(access(code, slot).state.rax == fresh && joins == 2, "post-fence access");
    // Address bits above bit 31 distinguish otherwise identical window indices.
    for (auto* cpu : {ref.get(), jit.get()}) cpu->map(high, span, 6);
    for (unsigned i = 0; i < 3; ++i) {
        access(store, high+256, old+i);
        check(access(code, slot).state.rax == fresh &&
              access(code, high+256).state.rax == old+i, "high window alias");
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
