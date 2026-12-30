// Profile-free fixture for the first-touch compiler and its checked control.
#include "ps5/cpu.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <tuple>

using namespace ps5::cpu;
namespace {
constexpr uint64_t base = 0x1900000;
constexpr uint8_t image[]{
    0x83, 0xc0, 0x01,  // add eax,1
    0x83, 0xe9, 0x01,  // sub ecx,1
    0x75, 0xf8,        // jnz base
    0xff, 0xe2,        // jmp rdx
    0xcc,              // wrong target
    0x9f,              // lahf (outside the initial native subset)
    0xcc,              // service
    0x83, 0xc0, 0x03,  // add eax,3
    0xcc               // service after resume
};

void verify(Engine& engine) {
    engine.map(base, 4096, 5);
    engine.write(base, image);
    auto thread = engine.create({.rip=base, .rdx=base+11, .rcx=5});
    if (arm_native_active(engine)) {
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        try {
            engine.run(thread, 128, limit);
            throw std::runtime_error("unprepared first-touch owner dispatched");
        } catch (const std::logic_error& error) {
            if (std::string_view(error.what()) != "arm_program_not_admitted" || engine.began_execution()) throw;
        }
        if (!prepare_arm_session(engine, limit)) throw std::runtime_error("cold admission");
    }
    for (unsigned trap : {12u, 16u}) {
        const auto result = engine.run(thread, 128, std::chrono::steady_clock::time_point::max());
        // SUB 1,1 sets ZF and PF. LAHF writes those bits and bit 1 to AH.
        if (result.reason != Reason::service || result.trap_pc != base+trap ||
            result.state.rip != base+trap+1 || result.state.rcx ||
            result.state.rax != (trap == 12 ? 0x4605u : 0x4608u))
            throw std::runtime_error("cold guest branch, flags or service resume mismatch");
    }
}

void exercise(Engine& cpu) {
    constexpr auto unlimited = std::chrono::steady_clock::time_point::max();
    auto loop = [&] {
        cpu.reset_thread(0,{.rip=base,.rcx=8192});
        auto start = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        auto e = cpu.run(0,3*8192+1,unlimited,base+8);
        auto elapsed = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-start;
        if (e.reason!=Reason::stopped || e.state.rax!=8192 || e.state.rcx || e.state.rip!=base+8)
            throw std::runtime_error("warm direct loop");
        return elapsed;
    };
    std::array<uint64_t,31> samples{};
    for (auto& value : samples) value=loop();
    cpu.profile_frame(2);
    std::sort(samples.begin(),samples.end());
    std::printf("direct iterations=8192 samples=31 median_cpu_ns=%llu p95_cpu_ns=%llu\n",
                samples[15],samples[29]);

    constexpr uint64_t data=base+0x10000, page=4096;
    constexpr uint8_t cross[]{0x48,0x83,0xc0,0xff,0x9f,0x83,0xc0,3,0xcc};
    constexpr uint8_t invalid[]{0x83,0xc0,1,0x0f,0x0b,0xcc};
    constexpr uint8_t missing[]{0xe9,0xbb,0x1e,0,0}; // From +320 to unmapped +8192.
    constexpr uint8_t ram[]{0x48,0x8b,7,0x48,0x83,0xc0,3,0x48,0x89,6,0xcc};
    constexpr uint8_t simd[]{0xf3,15,0x6f,7,0x83,0xc0,1,0xf3,15,0x7f,6,0xcc};
    constexpr uint8_t mixed[]{0x49,0x89,0xc0,0x49,0x31,0xc8,0x49,0x83,0xe8,0xff,0x4d,0x8d,0x48,8,
                              0x4d,0x39,0xc1,0x77,2,0x0f,0x0b,0xcc};
    // CALL RDI and CALL rel32 share a callee at +8, returning to distinct sites.
    constexpr uint8_t calls[]{0xff,0xd7,0x83,0xc0,3,0xcc,0xcc,0xcc,
                              0x83,0xc0,1,0xc3,0xcc,0xcc,0xcc,0xcc,
                              0xe8,0xf3,0xff,0xff,0xff,0xcc};
    auto ref=unicorn();
    verify(*ref);
    for (auto* engine : {ref.get(),&cpu}) {
        engine->map(base+page,page,5);
        engine->map(data,page,6);
        engine->write(base+page-2,cross);
        engine->write(base+32,invalid);
        engine->write(base+64,ram);
        engine->write(base+96,simd);
        engine->write(base+128,mixed);
        engine->write(base+192,std::array<uint8_t,2>{0xeb,0xfe});
        engine->write(base+256,calls);
        engine->write(base+320,missing);
    }
    auto compare = [&](unsigned offset, Reason expected, uint64_t src=data, uint64_t dst=data+32) {
        auto run = [&](Engine& engine) {
            std::array<uint8_t,64> bytes{};
            for (unsigned i=0; i<16; ++i) bytes[i]=uint8_t(13*i+1);
            engine.write(data,bytes);
            engine.reset_thread(0,{.rip=base+offset,.rsp=data+page,.fs=data,.rax=0x8000000000000000,
                                   .rdi=src,.rsi=dst,.rcx=9});
            auto e=engine.run(0,64,unlimited);
            engine.read(data,bytes);
            const auto& r=e.state;
            if (e.reason!=expected) throw std::runtime_error("unexpected exit "+std::to_string(offset));
            return std::tuple{r.rip,r.rsp,r.fs,r.rax,r.rcx,r.rsi,r.rdi,r.r8,r.r9,e.trap_pc,e.fault_address,bytes};
        };
        if (run(*ref)!=run(cpu)) throw std::runtime_error("cold differential "+std::to_string(offset));
    };
    // Reach the same fixed successors cold then warm. Checked LAHF, UD2,
    // service and bad fetch must preserve the exact resume or fault state.
    for (unsigned i=0;i<2;++i) {
        compare(page-2,Reason::service);
        compare(32,Reason::fault);
        compare(64,Reason::service);
        compare(320,Reason::fault);
    }
    compare(64,Reason::fault,data+page);
    compare(64,Reason::fault,data,data+page);
    compare(96,Reason::service);
    compare(128,Reason::service);
    compare(256,Reason::service,base+264);
    compare(272,Reason::service);
    cpu.profile_frame(3);
    // Rewrite only the second page of an already published instruction.
    for (auto* engine : {ref.get(),&cpu}) engine->write(base+page+1,std::array<uint8_t,1>{7});
    compare(page-2,Reason::service);
    cpu.profile_frame(4);

    cpu.reset_thread(0,{.rip=base+192});
    auto bounded=cpu.run(0,32,unlimited);
    if (bounded.reason!=Reason::budget || bounded.state.rip!=base+192)
        throw std::runtime_error("self-loop budget");
    std::jthread cancel([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        cpu.cancel();
    });
    auto stopped=cpu.run(0,1ull<<40,unlimited);
    if (stopped.reason!=Reason::cancelled || stopped.state.rip!=base+192)
        throw std::runtime_error("self-loop cancellation");
    cpu.profile_frame(5);
}
}

int main(int argc,char** argv) try {
    verify(*unicorn());
    const bool exercise_native = argc==2 && std::string_view(argv[1])=="--exercise";
    auto cpu = exercise_native ? native_arm64() : fexcore();
    verify(*cpu);
    cpu->profile_frame(1);
    if (exercise_native) exercise(*cpu);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return std::string_view(e.what())=="unicorn_host_cache_unavailable" ? 77 : 1;
}
