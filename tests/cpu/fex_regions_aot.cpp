#include "ps5/cpu.hpp"
#ifdef PS5_TEST_NATIVE_LAUNCH
#include "cpu/native_session.hpp"
#include "fex_defaults.hpp"
#include <cstdlib>
#endif
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <tuple>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x1700000, stack = code+0x8000, sp = stack+2048;
constexpr uint64_t src = code+0x10000, dst = code+0x20000, gpu = code+0x30000;
using Page = std::array<uint8_t, 4096>;
using Word = std::array<uint8_t, 8>;

auto observation(const Exit& e) {
    const auto& s = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, s.rip, s.rsp, s.fs, s.rax, s.rdi,
                    s.r11, s.rsi, s.rdx, s.rcx, s.r8, s.r9, s.rbp);
}
}

int main(int argc, char** argv) {
    std::array<uint8_t,43> image{};
    if (std::fread(image.data(),1,image.size(),stdin) != image.size())
        throw std::runtime_error("missing test image");
#ifdef PS5_TEST_NATIVE_LAUNCH
    using namespace ps5::runtime::live_profile;
    const auto caps = cpu_capabilities(std::getenv);
    const auto plan = select_cpu(CpuRequest::automatic, caps, scoped_requirements(false));
    if (plan.backend != ps5::runtime::Backend::fex || plan.arm_runtime != ArmRuntime::required ||
        arm_runtime_conflict(plan, std::getenv) ||
        !configure_arm_runtime(plan, std::getenv, [](const char* key, const char* value) {
            return setenv(key, value, 0) == 0;
        }) ||
        !configure_primary_fex(plan, std::getenv, [](const char* key) { return setenv(key, "1", 0) == 0; }))
        throw std::runtime_error("native launch configuration");
    auto ref = unicorn(), trial = ps5::runtime::make_engine(plan.backend);
    if (!arm_native_active(*trial)) throw std::runtime_error("missing generated dispatcher");
#else
    auto ref = unicorn(), trial = fexcore();
#endif
    for (auto cpu : {ref.get(), trial.get()}) {
        cpu->map(code,4096,5);
        cpu->write(code,image);
        cpu->map(gpu,16384,6);
        cpu->protect_data(gpu,16384,6);
        for (auto base : {src,dst,stack}) cpu->map(base,4096,6);
    }

#ifdef PS5_TEST_NATIVE_LAUNCH
    if (argc == 2) {
        using Clock = std::chrono::steady_clock;
        const auto finite = Clock::now() + 3s, forever = Clock::time_point::max();
        const std::string_view test = argv[1];
        if (test == "mismatch") trial->write(code+41, std::array<uint8_t,1>{0x27});
        const Registers initial{.rip=code,.rsp=sp,.rdi=dst,.rsi=src,.rcx=1};
        if (test == "cancelled") trial->cancel();
        if (prepare_arm_session(*ref, finite) || prepare_arm_session(*trial, {}) ||
            prepare_arm_session(*trial, forever) || prepare_arm_session(*trial, finite) != (test == "match") ||
            trial->began_execution())
            throw std::runtime_error("session preparation admission");
        if (test != "match") return 0;
        // The live loader may patch text before the first guest exists.
        trial->write(code, std::array<uint8_t,1>{0xcc});
        const auto id = trial->create(initial);
        const auto patch = trial->run(id,64,forever);
        if (patch.reason != Reason::service || patch.trap_pc != code)
            throw std::runtime_error("stale pre-creation text");
        trial->write(code,image);
        trial->reset_thread(id,initial);
        if (trial->run(id,64,{}).detail != "deadline" ||
            trial->run(id,64,forever).reason != Reason::service || prepare_arm_session(*trial,finite))
            throw std::runtime_error("session deadline scope");
        trial->cancel();
        if (trial->run(id,64,forever).detail != "cancelled")
            throw std::runtime_error("clockless session cancellation");
        return 0;
    }
#endif

    unsigned cases=0, cut=0;
    auto check = [&](unsigned budget, unsigned count=4, uint64_t from=src, uint64_t to=dst,
                     uint64_t stop=0, bool service=false, uint64_t target=0) {
        ++cases;
        auto run = [&](Engine& cpu) {
            Page input{}, output{}, locals{};
            for (unsigned i=4; i<input.size(); i+=8) input[i]=uint8_t(i+13);
            output.fill(0x55);
            cpu.write(src,input);
            cpu.write(dst,output);
            cpu.write(stack,locals);
            if (target) cpu.write(sp,std::bit_cast<Word>(target));
            const auto id=cpu.create({.rip=target?code+30:code,.rsp=sp,.rax=0x12345678,
                                      .rdi=to,.rsi=from,.rdx=0x123456789abcdef0ULL,.rcx=count});
            if (service) cpu.set_service_stop(id,stop);
            auto deadline = std::chrono::steady_clock::now()+3s;
            if (cut && cpu.run(id,cut,deadline).reason != Reason::budget)
                throw std::runtime_error("expected budget before continuation");
            unsigned joins=0;
            if (from == gpu) {
                cpu.write(gpu,input);
                if (!cpu.defer_gpu_writes(std::array{GpuWriteRange{gpu,4}}, [&] {
                    ++joins;
                    cpu.write(gpu,std::array<uint8_t,4>{7,0,0,0});
                })) throw std::runtime_error("GPU fence unavailable");
            }
            auto exit=cpu.run(id,budget,deadline,service?0:stop);
            if (from == gpu && joins != 1) throw std::runtime_error("missing GPU publication");
            return exit;
        };
        auto x=run(*ref),y=run(*trial);
        if (observation(x)!=observation(y)) throw std::runtime_error("state "+std::to_string(cases));
        Page expected{}, actual{};
        for (auto base : {src,dst,stack}) {
            ref->read(base,expected);
            trial->read(base,actual);
            if (expected!=actual) throw std::runtime_error("memory "+std::to_string(cases));
        }
        return y.reason;
    };
    if (check(8192,320) != Reason::service) throw std::runtime_error("full run");
    trial->profile_frame(1);
    // Change only the immediate in a nested callee and restore it at the same PC.
    for (auto cpu : {ref.get(),trial.get()}) cpu->write(code+41,std::array<uint8_t,1>{0x27});
    check(8192,320);
    trial->profile_frame(2);
    for (auto cpu : {ref.get(),trial.get()}) cpu->write(code,image);
    check(8192,320);
    trial->profile_frame(3);

    // Both conditional arms, with interrupts at every interior instruction.
    for (unsigned n=1; n<=26; ++n) {
        if (check(n) != Reason::budget) throw std::runtime_error("prefix");
        cut=n;
        if (check(1024) != Reason::service) throw std::runtime_error("resume");
        cut=0;
    }
    for (unsigned n : {1023,1024,1025,2047,2048,2049}) check(n,320);
    for (unsigned offset : {0,5,9,13,16,18,21,23,28,30,31,34,36,38,39,42})
        for (bool service : {false,true})
            if (check(1024,4,src,dst,code+offset,service) != Reason::stopped)
                throw std::runtime_error("stop");
    trial->profile_frame(4);

    // Faulting prefixes, aliasing, fenced input and returns outside the graph.
    for (auto pair : {std::pair{src+4092,dst},std::pair{src,dst+4092}})
        if (check(1024,4,pair.first,pair.second) != Reason::fault)
            throw std::runtime_error("fault");
    check(1024,4,src,src+4);
    check(1024,4,gpu);
    check(1024,4,src,dst,0,false,code+18);
    check(1024,4,src,dst,0,false,code+8192);
    trial->profile_frame(5);
    unsigned frame = 6;
#ifdef PS5_TEST_NATIVE_LAUNCH
    // A generated callee returns to an instruction outside the compiled image.
    // Its result and popped stack must reach the checked continuation intact.
    constexpr uint64_t continuation = code+64;
    for (auto cpu : {ref.get(),trial.get()})
        cpu->write(continuation, std::array<uint8_t,4>{0x83,0xc0,7,0xcc}); // add eax,7; int3
    auto handoff = [](Engine& cpu, uint64_t target) {
        cpu.write(sp, std::bit_cast<Word>(target));
        const auto id = cpu.create({.rip=code+31,.rsp=sp,.rax=5,.rdx=11,.rcx=1});
        return cpu.run(id, 16, std::chrono::steady_clock::now()+3s);
    };
    const auto reference = handoff(*ref, continuation), mixed = handoff(*trial, continuation);
    if (observation(reference) != observation(mixed) || mixed.reason != Reason::service ||
        mixed.state.rax != 23 || mixed.state.rsp != sp+8)
        throw std::runtime_error("native return to checked continuation");
    trial->profile_frame(frame++);
    // The inner RET normally goes to +28. Point it at the outer continuation
    // instead. The generated lookup must consume the live word exactly once.
    const auto expected = handoff(*ref, code+5), redirected = handoff(*trial, code+5);
    if (observation(expected) != observation(redirected) || redirected.reason != Reason::service ||
        redirected.state.rip != code+19 || redirected.state.rax != 16 ||
        redirected.state.rsp != sp+8 || redirected.state.rcx != 0)
        throw std::runtime_error("native return to alternate generated continuation");
    trial->profile_frame(frame++);
#endif
    ref->cancel();
    trial->cancel();
    if (check(1024) != Reason::cancelled) throw std::runtime_error("cancel");
    trial->profile_frame(frame);
}
