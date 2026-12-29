#include "cpu/cold_compiler.hpp"
#include "cpu/fex_memory.hpp"
#include "ps5/cpu.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
namespace {
constexpr uint64_t code=0x18c0000, data=code+16384, end=data+8192;
constexpr auto forever=std::chrono::steady_clock::time_point::max();
constexpr uint8_t load[]{0x48,0x63,7,0xcc}; // MOVSXD RAX,dword [RDI]
void check(bool ok, const char* msg) { if (!ok) throw std::runtime_error(msg); }
using Word=std::array<uint8_t,4>;
auto observe(const Exit& e) {
    return std::tuple{e.reason,e.detail,e.fault_address,e.trap_pc,
                      std::bit_cast<std::array<uint64_t,12>>(e.state)};
}

// Inspect the native boundary before a checked retry can hide an early
// write. Check the complete bank and flags, including destination aliases.
void boundary() {
    FexMemory m;
    auto* text=m.map(code,4096,5);
    auto* bytes=m.map(data,8192,6);
    constexpr uint8_t image[][8]{
        {0x48,0x63,7},              // RAX <- [RDI]
        {0x48,0x63,0x3f},           // RDI <- [RDI]
        {0x4f,0x63,0x5c,0x81,0xf0}, // R11 <- [R9+R8*4-16]
        {0x48,0x63,0x15},           // RDX <- [RIP+disp32]
        {0x63,7},                   // no REX.W
        {0x48,0x63,0xc1},           // RAX <- sign-extended ECX
        {0x66,0x48,0x63,7},         // unsupported prefix
    };
    std::memcpy(text,image,sizeof(image));
    constexpr int32_t disp=data-(code+24+7);
    std::memcpy(text+27,&disp,4);
    std::memcpy(text+4094,load,2); // ModRM missing
    cold::Compiler owner;
    check(owner.active(),"missing JIT");
    constexpr auto value=uint32_t{0x80000001};
    std::memcpy(bytes,&value,4);
    std::array<uint64_t,16> seed{};
    seed.fill(0xdecafbad12345678);
    seed[1]=0x1234567880000001;
    seed[7]=seed[9]=data;
    seed[8]=4;
    auto run=[&](unsigned off, unsigned length=0, unsigned dst=0, uint8_t cancel=0) {
        auto regs=seed, expected=seed;
        arm_native::Bank bank{regs.data(),nullptr,nullptr,code+off,1,0,0x8d7,0x1f80,false};
        const bool bridge=owner.run(m,bank,0,0,cancel);
        if (length) expected[dst]=0xffffffff80000001;
        check(bridge==(!length && !cancel) && bank.pc==code+off+length &&
              bank.left==!length && bank.flags==0x8d7 && regs==expected,"native MOVSXD boundary");
    };
    run(0,3);
    run(8,3,7);
    run(16,5,11);
    run(24,7,2);
    run(40,3);
    for (auto off:{32,48,4094}) run(off);
    run(0,0,0,1);
    const std::array fence{GpuWriteRange{data,4}};
    m.fence_gpu_pages(fence);
    run(0);
    m.release_gpu_pages();
    run(0,3);
    seed[7]=end-3;
    run(0);
}

auto differential(Engine& cpu) {
    // CMP sets CF. JB must still skip UD2 after the load.
    constexpr uint8_t image[]{0x83,0xfa,1,0x48,0x63,7,0x72,2,0x0f,0x0b,0xcc};
    cpu.write(code+32,image);
    std::vector<decltype(observe(Exit{}))> results;
    for (auto value:{0u,0x7fffffffu,0x80000000u,0xffffffffu}) {
        for (auto src:{data,data+1,data+4093,data+4094,data+4095,end-4}) {
            cpu.write(src,std::bit_cast<Word>(value));
            for (unsigned split:{0,1,2,3}) {
                cpu.reset_thread(0,{.rip=code+32,.rax=0x123456789abcdef0,.rdi=src});
                if (split) {
                    auto cut=cpu.run(0,split,forever);
                    check(cut.reason==Reason::budget,"MOVSXD budget");
                    results.push_back(observe(cut));
                }
                auto e=cpu.run(0,8,forever);
                check(e.reason==Reason::service && e.trap_pc==code+42 &&
                      e.state.rax==uint64_t(int64_t(int32_t(value))),"MOVSXD result");
                results.push_back(observe(e));
            }
        }
    }
    for (auto src:{end-3,end-2,end-1,end}) {
        cpu.reset_thread(0,{.rip=code+32,.rax=0xdecafbad,.rdi=src});
        auto e=cpu.run(0,8,forever);
        check(e.reason==Reason::fault && e.state.rip==code+35 && e.state.rax==0xdecafbad,
              "MOVSXD fault modified destination");
        results.push_back(observe(e));
    }
    return results;
}

void prepare(Engine& cpu) {
    // MOVSXD RAX,[RDI], SUB ECX,1, JNZ start, INT3.
    constexpr uint8_t loop[]{0x48,0x63,7,0x83,0xe9,1,0x75,0xf8,0xcc};
    cpu.map(code,4096,5);
    cpu.map(data,8192,4);
    cpu.write(code,loop);
    cpu.write(data,std::bit_cast<Word>(0x80000001u));
    check(cpu.create({.rip=code})==0,"first thread");
}
}

int main(int argc, char** argv) try {
    auto cpu=fexcore();
    if (!arm_native_active(*cpu)) return 77;
    const bool bench=argc==2 && std::string_view(argv[1])=="--bench";
    enable_native_instruction_guard(*cpu);
    prepare(*cpu);
    constexpr unsigned n=4096;
    auto run=[&] {
        cpu->reset_thread(0,{.rip=code,.rdi=data,.rcx=n});
        const auto start=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        auto e=cpu->run(0,n*3+2,forever);
        auto elapsed=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-start;
        check(e.reason==Reason::service && e.state.rax==0xffffffff80000001 && !e.state.rcx,
              "warm MOVSXD loop");
        return elapsed;
    };
    run();
    cpu->profile_frame(1);
    std::array<uint64_t,9> samples{};
    for (auto& t:samples) t=run();
    cpu->profile_frame(2);
    std::sort(samples.begin(),samples.end());
    std::printf("loads=%u samples=%zu median_cpu_ns=%llu\n",n,samples.size(),samples[4]);
    if (bench) return 0;
    boundary();
    auto oracle=unicorn();
    prepare(*oracle);
    check(differential(*oracle)==differential(*cpu),"MOVSXD differential");
    cpu->profile_frame(3);
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
