#include "ps5/cpu.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <tuple>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x180000, target = code + 64, data = 0x100004000;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}
}

int main(int argc, char**) {
    const bool observe = argc == 1;
    auto ref = unicorn(), trial = fexcore();
    enable_native_instruction_guard(*trial);
#if __has_include(<unicorn/x86-resident-dispatch.h>) && __has_include(<unicorn/x86-checked-guard.h>)
    std::fprintf(stderr, "RESIDENT_AVAILABLE\n");
#endif
    if (observe) check(!trial->observe_preserved_gprs(0), "missing worker");
    constexpr uint8_t start[]{
        0x0f,0xae,0x57,0x64,       // ldmxcsr [rdi+100]
        0xc5,0xfe,0x6f,0x1f,       // vmovdqu ymm3,[rdi]
        0x48,0x83,0xc0,1,          // add rax,1
        0x48,0x89,0xfb,            // mov rbx,rdi
        0x49,0x89,0xe4,            // mov r12,rsp
        0x49,0x89,0xd5,            // mov r13,rdx
        0x49,0x89,0xce,            // mov r14,rcx
        0x49,0x89,0xc7,            // mov r15,rax
        0xcc,
        0x49,0x89,0xc0,            // mov r8,rax (host result)
        0xc5,0xfc,0x57,0xd3,       // vxorps ymm2,ymm0,ymm3
        0xcc,0xc3,                 // checked service return
    };
    constexpr uint8_t resume[]{
        0x4d,0x89,0xf9,            // mov r9,r15
        0x9f,                      // lahf in Unicorn observes ADD flags
        0xc5,0xfe,0x7f,0x57,0x20,  // vmovdqu [rdi+32],ymm2
        0xc5,0xfe,0x7f,0x47,0x40,  // vmovdqu [rdi+64],ymm0
        0x0f,0xae,0x5f,0x60,       // stmxcsr [rdi+96]
        0xcc,
    };
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 8192, 5);
        cpu->map(data, 4096, 6);
        cpu->write(code, start);
        cpu->write(target, resume);
    }
    struct Pair { unsigned a, b; };
    std::array<Pair, 2> threads{};
    auto deadline = [] { return std::chrono::steady_clock::now() + 3s; };
    auto compare = [&](Pair ids, Reason reason, unsigned budget = 64) {
        auto a = ref->run(ids.a, budget, deadline());
        auto b = trial->run(ids.b, budget, deadline());
        check(a.reason == reason && state(a) == state(b), "lazy boundary state");
        return b;
    };
    for (unsigned i = 0; i < threads.size(); ++i) {
        const auto addr = data + i * 256;
        Registers input{.rip=code, .rsp=addr + 128, .rax=UINT64_MAX - i, .rdi=addr,
                        .rdx=0x1234 + i, .rcx=0x5678 + i};
        std::array<uint8_t, 136> seed{};
        for (unsigned j = 0; j < 32; ++j) seed[j] = uint8_t(13 * i + 7 * j);
        seed[100] = uint8_t(0x80 + i); // masked, distinct sticky flags
        seed[101] = 0x1f;
        std::memcpy(seed.data() + 128, &target, sizeof(target));
        for (auto* cpu : {ref.get(), trial.get()}) cpu->write(addr, seed);
        threads[i] = {ref->create(input), trial->create(input)};
    }
    auto verify = [&](Pair ids) {
        if (!observe) return;
        const auto saved = ref->jump_state(ids.a);
        const PreservedGprs expected{saved.rbx, saved.r12, saved.r13, saved.r14, saved.r15};
        check(ref->observe_preserved_gprs(ids.a) == expected, "saved GPRs");
        check(trial->observe_preserved_gprs(ids.b) == expected, "preserved GPRs");
    };
    // Keep one context live through a budget cut and two service exits,
    // then switch away with a pending vector before running the fallback.
    for (auto ids : threads) {
        compare(ids, Reason::budget, 2);
        compare(ids, Reason::service);
        verify(ids);
        if (ids.b != threads.front().b) verify(threads.front());
        verify(ids);
        ref->set_rax(ids.a, 0x1234 + ids.a);
        trial->set_rax(ids.b, 0x1234 + ids.a);
        auto trap = compare(ids, Reason::service);
        ref->set_r11(ids.a, 0x5678);
        trial->set_r11(ids.b, 0x5678);
        check(!trial->try_checked_service_ret(ids.b, 64, deadline(), target + 1, trap),
              "accepted mismatched return target");
        auto a = ref->run(ids.a, 64, deadline(), target);
        auto committed = trial->try_checked_service_ret(ids.b, 64, deadline(), target, trap);
#if __has_include(<unicorn/x86-checked-ret.h>)
        const bool worker = arm_native_active(*trial) && ids.b != threads.front().b;
        check(committed.has_value() == !worker, "checked service return ownership");
#endif
        auto b = committed ? *committed : trial->run(ids.b, 64, deadline(), target);
        check(a.reason == Reason::stopped && state(a) == state(b), "checked return state");
    }
    for (auto ids : threads) {
        ref->set_double_result(ids.a, 1.25);
        trial->set_double_result(ids.b, 1.25);
        auto exit = compare(ids, Reason::service);
        std::array<uint8_t,100> a{}, b{};
        ref->read(exit.state.rdi, a);
        trial->read(exit.state.rdi, b);
        check(a == b, "YMM or MXCSR mismatch");
        verify(ids);
        auto x = ref->jump_state(ids.a), y = trial->jump_state(ids.b);
        check(x.r15 == y.r15 && x.mxcsr == y.mxcsr, "jump state mismatch");
    }

    // A statically linked service pauses before its entry, sets RAX and
    // redirects RIP to its own RET. Resume through the guest instruction.
    constexpr uint64_t entry = code + sizeof(start) - 2;
    Registers input{.rip=code, .rsp=data + 128, .rax=23, .rdi=data};
    Pair ids{ref->create(input), trial->create(input)};
    ref->set_service_stop(ids.a, entry);
    trial->set_service_stop(ids.b, entry);
    compare(ids, Reason::service);
    compare(ids, Reason::stopped);
    ref->service_ret(ids.a, entry, input.rsp, entry + 1, 0x1234);
    trial->service_ret(ids.b, entry, input.rsp, entry + 1, 0x1234);
    ref->set_scalar_result(ids.a, 3.25f);
    trial->set_scalar_result(ids.b, 3.25f);
    check(ref->scalar_args(ids.a) == trial->scalar_args(ids.b), "resident scalar result");
    auto returned = compare(ids, Reason::service);
    check(returned.state.rsp == input.rsp + 8 && (returned.state.rax & 255) == 0x34,
          "static service return");
}
