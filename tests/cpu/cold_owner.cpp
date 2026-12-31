#include "native_service_compiled.hpp"
#include "cpu/cold_access.hpp"
#include <algorithm>
#include <numeric>
#include <random>

using namespace ps5::cpu;
using namespace ps5::cpu::compiled_service;

namespace {
constexpr uint64_t base = 0x2020000, page = 4096;
void revocation() {
    FexMemory memory;
    auto* p = memory.map(base, 2*page, 6);
    cold::WindowCache windows;
    cold::AccessStats stats;
    constexpr auto cross = base + page - 3;
    auto grant = [&] { return cold::Access(memory, windows, stats); };
    {
        auto a = grant();
        check(a.resolve(base, 8, false) == p && a.resolve(cross, 8, true) == p+page-3, "borrow");
        check(!a.resolve(base-1, 8, false) && !a.resolve(base+2*page-7, 8, true), "grant bounds");
    }
    memory.protect(base+page, page, 4);
    {
        auto a = grant();
        check(a.resolve(cross, 8, false) && !a.resolve(cross, 8, true), "revoked grant");
    }
    memory.protect(base+page, page, 6);
    const std::array fence{GpuWriteRange{base+page, 8}};
    memory.fence_gpu_pages(fence);
    check(!grant().resolve(cross, 8, false), "stale GPU grant");
    memory.release_gpu_pages();
    check(grant().resolve(cross, 8, true), "no grant after publication");
    memory.watch_gpu_reads(fence);
    check(!grant().resolve(cross, 8, false), "watched cross-page read");
    memory.watch_gpu_reads({});
    memory.discard_unpublished(base, 2*page);
    check(!grant().resolve(base, 8, false), "stale rollback");
}

auto memory_run(Engine& cpu) {
    // SUB sets CF. DEC must preserve it and change the other arithmetic
    // flags. LAHF observes them after the unaligned load and store.
    constexpr uint8_t image[]{0x83,0xea,1,0xff,0xc9,0x48,0x8b,7,0x48,0x89,6,0x9f,0xcc};
    constexpr auto src = base+page-3, dst = base+3*page-1;
    cpu.map(code, page, 5);
    cpu.map(base, 4*page, 6);
    cpu.write(code, image);
    cpu.write(src, std::bit_cast<Word>(uint64_t{0x8070605040302010}));
    auto id = cpu.create({.rip=code,.rdi=src,.rsi=dst,.rcx=1});
    if (native_service_text(cpu)) check(prepare_arm_session(cpu, forever), "cold preparation");
    // Force a due check in the continuous owner as well as the entry gate.
    auto e = cpu.run(id, 1025, forever);
    check(e.reason == Reason::service && e.state.rax == 0x8070605040304710 &&
          e.state.rdx == 0xffffffff && !e.state.rcx, "DEC or unaligned state");
    Word bytes{};
    cpu.read(dst, bytes);
    check(std::bit_cast<uint64_t>(bytes) == 0x8070605040302010, "cross-page store");
    cpu.profile_frame(1);
    return std::tuple{observe(e), bytes};
}

// Same ring, guest addresses, payload and dependency chain for both paths.
// Each owner uses its own window count.
template<bool Cold>
[[gnu::noinline]] uint64_t chase(FexMemory& m, uint64_t addr, unsigned n, cold::AccessStats& stats) {
    auto run = [&](auto resolve) {
        for (unsigned i=0; i<n; ++i) {
            auto* p = resolve(addr);
            check(p, "chase fault");
            std::memcpy(&addr, p, 8);
        }
        return addr;
    };
    if constexpr (Cold) {
        cold::WindowCache windows;
        cold::Access access(m, windows, stats);
        return run([&](uint64_t at) { return access.resolve(at, 8, false); });
    } else {
        arm_native::WindowCache windows;
        return run([&](uint64_t at) { return windows.select(at).access<false>(m, at, 8); });
    }
}

void ram(unsigned n) {
    FexMemory m;
    auto* bytes = m.map(base, page, 6);
    std::array<uint64_t, page/8> ring;
    std::iota(ring.begin(), ring.end(), 0);
    std::shuffle(ring.begin(), ring.end(), std::mt19937(445));
    for (unsigned i=0; i<ring.size(); ++i) {
        auto next = base + 8*ring[(i+1)%ring.size()];
        std::memcpy(bytes + 8*ring[i], &next, 8);
    }
    constexpr std::array run{chase<false>, chase<true>};
    for (unsigned k=0; k<2; ++k) {
        cold::AccessStats stats;
        const auto start = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        const auto result = run[k](m, base+8*ring[0], n, stats);
        const double elapsed = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-start;
        check(result == base+8*ring[n%ring.size()], "chase mismatch");
#ifdef PS5_ARM_MEMORY_STATS
        if (k) check(stats.proofs == 1 && stats.reuse == n-1 && !stats.slow, "repeated proof");
#endif
        std::printf("cold=%u loads=%u ns_per_load=%.3f proofs=%llu reuse=%llu mapping_ns=%llu total_ns=%.0f\n",
                    k, n, elapsed/n, stats.proofs, stats.reuse, stats.mapping_ns, elapsed);
    }
}
}

int main(int argc, char** argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--bench-ram") {
        ram(1'000'003);
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--bench") {
        bench(true, false);
        return 0;
    }
    setenv("PS5_EXPERIMENT_ARM_COLD", "0", 1);
    {
        auto control = fexcore();
        check(!arm_native_active(*control) && !native_service_text(*control) &&
              !prepare_arm_session(*control, forever), "cold leakage");
    }
    setenv("PS5_EXPERIMENT_ARM_COLD", "1", 1);
    revocation();
    ram(1024);
    unsetenv("PS5_EXPERIMENT_ARM_SERVICE_RESUME");
    check(memory_run(*unicorn()) == memory_run(*fexcore()), "memory differential");
    for (auto test : {Case::normal, Case::missing, Case::redirected, Case::after_cancel, Case::before_cancel,
                      Case::bad_slot, Case::bad_stub, Case::slot_fence, Case::stack_fence,
                      Case::unrelated_fence, Case::short_budget, Case::exhausted, Case::miss,
                      Case::finite_deadline, Case::stop_at_ret, Case::unprepared})
        compare(test);
    compare(Case::normal, 0x7fc00000);
    unsetenv("PS5_EXPERIMENT_ARM_SERVICE_RESUME");
    setenv("PS5_FEX_LAZY_STATE", "0", 1);
    check(run(*unicorn(), Case::normal, 0x3fa00000, 32) ==
          run(*fexcore(), Case::normal, 0x3fa00000, 32), "eager service state");
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
