#include "cpu/native_threads.hpp"
#include "native_flags.hpp"
#ifdef PS5_ARM_SERVICE_RESUME
#include "native_service_compiled.hpp"
#endif
#include <string_view>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <tuple>

using namespace ps5::cpu;
using namespace std::chrono_literals;
namespace {
void check(bool ok, const char* error) {
    if (!ok) throw std::runtime_error(error);
}

auto state(const Exit& e) {
    const auto& s = e.state;
    return std::tie(e.reason, e.trap_pc, e.detail, e.fault_address, s.rip, s.rsp, s.fs, s.rax,
                    s.rdi, s.r11, s.rsi, s.rdx, s.rcx, s.r8, s.r9, s.rbp);
}
}

int main(int argc, char** argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--compiled") {
#ifdef PS5_ARM_SERVICE_RESUME
        for (uint32_t lane : {0u, 0x80000000u, 0x3fa00000u, 0x7fc01234u, 0xff800123u})
            compiled_service::compare(compiled_service::Case::normal, lane);
        return 0;
#else
        return 77;
#endif
    }
    constexpr uint64_t code = 0x1700000, entry = code+64, target = code+36, after = code+128,
                       cold = code+192, data = code+16384;
    // Target is the ADD/RET entry of the generated integer fixture. Other
    // instructions exercise checked FEX, and LAHF forces a reference resume.
    std::array<uint8_t,43> image{};
    check(std::fread(image.data(),1,image.size(),stdin) == image.size(), "missing image");
    if (argc == 2 && std::string_view(argv[1]) == "--flags") {
        flag_fixture::run(image);
        return 0;
    }
    using Clock = std::chrono::steady_clock;
    const bool clockless = argc == 2 && std::string_view(argv[1]) == "--clockless";
    // Start on a wide due point, including the checked RET and LAHF fallback.
    const uint64_t quantum = clockless ? 512001 : 64;
    const auto deadline = [clockless] {
        return clockless ? Clock::time_point::max() : Clock::now() + 3s;
    };
    constexpr uint8_t load[]{
        0xc5,0xfe,0x6f,0x07,      // vmovdqu ymm0,[rdi]
        0xc5,0xfe,0x6f,0x4f,32,   // vmovdqu ymm1,[rdi+32]
        0x48,0x89,0xfb,           // mov rbx,rdi
        0x49,0x89,0xc7,           // mov r15,rax
        0x48,0x83,0xc0,1, 0xcc,0xc3
    };
    constexpr uint8_t resume[]{
        0x90,0xcc,0x9f,           // nop; int3; lahf
        0xc5,0xfe,0x7f,0x47,64,   // vmovdqu [rdi+64],ymm0
        0xc5,0xfe,0x7f,0x4f,96,   // vmovdqu [rdi+96],ymm1
        0x0f,0xae,0x9f,128,0,0,0, // stmxcsr [rdi+128]
        0xcc
    };
    constexpr uint8_t integer[]{0x48,0x83,0xc0,1,0xcc};
    auto ref = unicorn(), trial = fexcore();
    enable_native_instruction_guard(*trial);
    const bool arm = arm_native_active(*trial);
    std::array<unsigned,2> ids{};
    std::array<std::array<uint8_t,64>,2> expected{};
    for (auto cpu : {ref.get(),trial.get()}) {
        cpu->map(code,8192,5);
        cpu->map(data,4096,6);
        cpu->write(code,image);
        cpu->write(entry,load);
        cpu->write(after,resume);
        cpu->write(cold,integer);
        for (unsigned i=0; i<ids.size(); ++i) {
            const auto addr = data + 256*i;
            auto& seed = expected[i];
            for (unsigned j=0; j<seed.size(); ++j) seed[j] = uint8_t(13*i + 7*j + 1);
            const float x = i ? -0.0f : 1.25f;
            std::memcpy(seed.data(), &x, 4);
            cpu->write(addr,seed);
            cpu->write(addr+192,std::bit_cast<std::array<uint8_t,16>>(std::array{target,after}));
            const auto id = cpu->create({.rip=entry, .rsp=addr+192, .rax=0x20+i, .rdi=addr, .rdx=3});
            if (cpu == ref.get()) ids[i] = id;
            else check(ids[i] == id,"context order");
        }
    }
    auto compare = [&](unsigned id, Reason reason, uint64_t budget = 0) {
        if (!budget) budget = quantum;
        auto a = ref->run(id,budget,deadline());
        auto b = trial->run(id,budget,deadline());
        check(a.reason == reason && state(a) == state(b),"dispatch state");
        return b;
    };
    auto preserved = [&](unsigned i) {
        const PreservedGprs expected{data + 256*i, 0, 0, 0, 0x20+i};
        check(trial->observe_preserved_gprs(ids[i]) == expected, "worker preserved GPRs");
    };
    auto args = [&](unsigned id) {
        check(std::bit_cast<uint64_t>(ref->scalar_args(id)) == std::bit_cast<uint64_t>(trial->scalar_args(id)),
              "scalar arguments");
        for (unsigned k=0; k<2; ++k)
            check(std::bit_cast<uint64_t>(ref->double_arg(id,k)) == std::bit_cast<uint64_t>(trial->double_arg(id,k)),
                  "double argument");
    };
    for (unsigned i=0; i<ids.size(); ++i) {
        auto id = ids[i];
        auto trap = compare(id,Reason::service);
        preserved(i);
        args(id);
        const float result = i ? -2.75f : -0.0f;
        std::memcpy(expected[i].data(),&result,4);
        for (auto cpu : {ref.get(),trial.get()}) {
            cpu->set_scalar_result(id,result);
            cpu->set_rax(id,42+i);
        }
        args(id);
        check(!trial->try_checked_service_ret(id,quantum,deadline(),target+1,trap), "wrong target");
        auto fast = trial->try_checked_service_ret(id,quantum,deadline(),target,trap);
        if (arm && i) check(!fast,"worker shortcut");
        auto a = ref->run(id,quantum,deadline(),target);
        auto b = fast ? *fast : trial->run(id,quantum,deadline(),target);
        check(a.reason == Reason::stopped && state(a) == state(b),"RET state");
#if __has_include(<unicorn/x86-checked-ret.h>)
        if (!i) check(fast.has_value(),"primary checked RET");
#endif
        // Resume at the linked ADD/RET, preserving dirty vector state.
        compare(id,Reason::budget,3);
        check(compare(id,Reason::service).trap_pc == after+1,"continuation");
        preserved(0);
        preserved(i);
        args(id);
    }
    // First update a saved context while the worker's bank is still live.
    // Then resume the worker with an unspilled result into the fallback.
    const double saved = -17.625;
    for (auto cpu : {ref.get(),trial.get()}) cpu->set_double_result(ids[0],saved);
    std::memcpy(expected[0].data(),&saved,8);
    args(ids[0]);
    args(ids[1]);
    for (unsigned i : {1u,0u}) {
        auto id = ids[i];
        check(compare(id,Reason::service).trap_pc == after+sizeof(resume)-1,"fallback");
        preserved(i);
        std::array<uint8_t,68> a{},b{};
        ref->read(data+256*i+64,a);
        trial->read(data+256*i+64,b);
        check(a == b && !std::memcmp(b.data(),expected[i].data(),64),"lanes or MXCSR");
    }
    trial->profile_frame(1);
    if (clockless) {
        // The next call must still honor a newly supplied finite deadline.
        auto e = trial->run(ids[0], quantum, Clock::time_point{});
        check(e.reason == Reason::cancelled && e.detail == "deadline", "deadline after unlimited run");
        trial->profile_frame(2);
    }
    const auto stats = arm_native::thread_stats(*trial);
    check(arm ? stats.workers == 1 && stats.handoffs >= 4 : !stats.handoffs,"owner handoff");

    // A GPR-only block with vector banking off must never read an old
    // guest's XMM0. A clean live vector must become dirty on host write.
    auto id = ref->create({.rip=cold});
    check(id == trial->create({.rip=cold}),"cold context");
    for (auto cpu : {ref.get(),trial.get()}) cpu->set_double_result(id,9.5);
    compare(id,Reason::service);
    check(trial->double_arg(id) == 9.5,"stale vector");
    for (auto cpu : {ref.get(),trial.get()}) cpu->set_double_result(id,-32.25);
    trial->jump_state(id); // forces spill
    check(trial->double_arg(id) == ref->double_arg(id),"dirty bit");
    if (clockless) {
        trial->cancel();
        auto e = trial->run(id, quantum, deadline());
        check(e.reason == Reason::cancelled && e.detail == "cancelled", "unlimited cancellation");
    }
} catch (const std::exception& e) {
    std::fprintf(stderr,"native_service_xmm %s\n",e.what());
    return 1;
}
