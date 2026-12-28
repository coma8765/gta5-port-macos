#include "cpu/cold_compiler.hpp"
#include "cpu/fex_memory.hpp"
#include "ps5/cpu.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <tuple>

using namespace ps5::cpu;
namespace {
#include "service_fixture.inc"

constexpr auto forever = std::chrono::steady_clock::time_point::max();
constexpr uint64_t code = 0x1920000, entry = code+512, data = code+16384;
constexpr uint64_t src = data+4093, dst = data+8192-3, edge = data+16384;
constexpr uint8_t ops[]{
    0xc5,0xfa,0x6f,0xc9,       // vmovdqu xmm1,xmm1 (clear dirty upper half)
    0xc4,0xc1,0x7e,0x6f,0xd0,  // vmovdqu ymm2,ymm8 (high source)
    0xc5,0x70,0x57,0xc1,       // vxorps xmm8,xmm1,xmm1
    0xc5,0xe5,0xef,0xdb,       // vpxor ymm3,ymm3,ymm3
    0xc5,0xd1,0x57,0xe5,       // vxorpd xmm4,xmm5,xmm5
    0xc5,0xfe,0x7f,0xf7,       // vmovdqu ymm7,ymm6
    0xc4,0xc1,0x7a,0x7f,0xf1,  // vmovdqu xmm9,xmm6 (high destination)
    0xc5,0x78,0x10,0xd7,       // vmovups xmm10,xmm7
    0x8d,0x42,3,               // lea eax,[rdx+3] preserves seed's CMP
    0xcc
};
using Image = std::array<uint8_t, 512>;
void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

auto observe(const Exit& e) {
    return std::tuple{e.reason, e.detail, e.fault_address, e.trap_pc,
                      std::bit_cast<std::array<uint64_t,12>>(e.state)};
}

// Inspect the exact cold boundary before a checked retry can mask a partial
// write. Each unsupported or denied operation must leave every bank intact.
void boundary() {
    cold::Compiler owner;
    check(owner.active(),"missing native compiler");
    FexMemory memory;
    auto* text=memory.map(code,4096,5);
    auto* bytes=memory.map(data,4096,6);
    std::memset(bytes,0x5a,4096);
    constexpr uint8_t cases[][8]{
        {0xc5,0xf0,0x57,0xc2},       // non-identical XOR sources
        {0xc5,0xf2,0x6f,0xc9},       // reserved vvvv on VMOVDQU
        {0xc4,0xe2,0x7e,0x6f,0xc0},  // wrong map
        {0xc5,0xf8,0x28,0x07},       // aligned move outside this memory subset
        {0xc5,0xfe,0x6f,0x07},       // second page missing
        {0xc5,0xfe,0x7f,0x07}
    };
    std::memcpy(text,cases,sizeof(cases));
    text[4095]=0xc4;
    std::memcpy(text+64,ops,4); // VMOVDQU xmm1,xmm1
    std::array<uint64_t,16> regs{};
    regs[7]=data+4093;
    const auto before=regs;
    std::array<uint8_t,256> lo,hi;
    lo.fill(0x82);
    hi.fill(0x66);
    const auto old_lo=lo, old_hi=hi;
    uint8_t cancel{};
    arm_native::Bank bank{regs.data(),lo.data(),hi.data(),code,1,0,0x97,0x1fa0,false};
    auto pristine=[&](uint64_t pc) {
        check(bank.pc==pc && bank.left==1 && bank.flags==0x97 && bank.mxcsr==0x1fa0 &&
              !bank.dirty && regs==before && lo==old_lo && hi==old_hi &&
              std::all_of(bytes,bytes+4096,[](uint8_t v){return v==0x5a;}), "partial VEX effect");
    };
    for (unsigned i=0; i<=std::size(cases); ++i) {
        const auto pc=code+(i==std::size(cases)?4095:i*8);
        bank.pc=pc;
        check(owner.run(memory,bank,0,0,cancel),"unsupported VEX accepted");
        pristine(pc);
    }
    bank.pc=code+64;
    cold::VectorInputs sources{};
    check(!owner.run(memory,bank,0,0,cancel,nullptr,&sources) && sources.request==2,
          "wrong lazy source");
    pristine(code+64);
    bank.dirty=2; // A prior instruction owns XMM1. Never reread its paused value.
    sources.request=0;
    check(!owner.run(memory,bank,0,0,cancel,nullptr,&sources) && !sources.request &&
          bank.pc==code+68 && !bank.left && bank.dirty==2, "stale lane transfer");
    auto expected=old_hi;
    std::fill_n(expected.begin()+16,16,0);
    check(hi==expected && lo==old_lo, "aliasing vector write");
}

struct Test {
    Engine& cpu;
    Image seed;
    unsigned id;
    Registers initial{.rip=code, .rsp=data+12288, .rdi=src, .rsi=dst-32, .rdx=1, .r8=entry};
    explicit Test(Engine& cpu) : cpu(cpu) {
        cpu.map(code,4096,5);
        cpu.map(data,16384,6);
        cpu.write(code,service_seed);
        cpu.write(entry,ops);
        cpu.write(entry+sizeof(ops),service_dump);
        cpu.write(entry+256,std::array<uint8_t,10>{0xc5,0xfe,0x6f,7,0xcc,0xc5,0xfe,0x7f,7,0xcc});
        for (unsigned i=0; i<seed.size(); ++i) seed[i]=uint8_t(1+17*i+11*(i/32));
        cpu.write(src,seed);
        id=cpu.create(initial);
    }

    Exit step(unsigned split=0) {
        cpu.reset_thread(id,initial);
        if (split) check(cpu.run(id,split,forever).reason==Reason::budget, "budget cut");
        auto e=cpu.run(id,128,forever);
        check(e.reason==Reason::service && e.trap_pc==entry+sizeof(ops)-1 && e.state.rax==4,
              "vector to integer service");
        return e;
    }
    auto dump() {
        const auto e=cpu.run(id,64,forever);
        check(e.reason==Reason::service && (e.state.rcx&0x8d5)==0x95, "vector clobbered flags");
        Image bytes{};
        cpu.read(dst,bytes);
        auto expected=seed;
        auto src_reg=[&](unsigned i){return seed.begin()+32*i;};
        auto out=[&](unsigned i){return expected.begin()+32*i;};
        std::fill_n(out(1)+16,16,0);
        std::copy_n(src_reg(8),32,out(2));
        for (unsigned i:{3u,4u,8u}) std::fill_n(out(i),32,0);
        std::copy_n(src_reg(6),32,out(7));
        for (unsigned i:{9u,10u}) {
            std::copy_n(src_reg(6),16,out(i));
            std::fill_n(out(i)+16,16,0);
        }
        check(bytes==expected,"vector lane mismatch");
        return std::tuple{observe(e),cpu.jump_state(id).mxcsr,bytes};
    }
    auto fault(bool store) {
        const auto pc=entry+256+5*store;
        std::array<uint8_t,12> tail;
        tail.fill(0x5a);
        cpu.write(edge-tail.size(),tail);
        cpu.reset_thread(id,{.rip=pc,.rdi=edge-tail.size()});
        auto e=cpu.run(id,64,forever);
        check(e.reason==Reason::fault && e.state.rip==pc,"faulting vector PC");
        std::array<uint8_t,12> actual;
        cpu.read(edge-tail.size(),actual);
        check(actual==tail,"partial vector store");
        return observe(e);
    }
};
}

int main(int argc, char** argv) try {
    check(argc==1 || (argc==2 && std::string_view(argv[1])=="--bench"), "usage: cold_vex_test [--bench]");
    auto oracle=unicorn(), trial=fexcore();
    if (argc==1 && arm_native_active(*trial)) boundary();
    enable_native_instruction_guard(*trial);
    Test a{*oracle}, b{*trial};
    check(observe(a.step())==observe(b.step()),"initial service");
    trial->profile_frame(1);
    constexpr unsigned n=128;
    auto start=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    for (unsigned i=0;i<n;++i) b.step();
    auto elapsed=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-start;
    trial->profile_frame(2);
    check(a.dump()==b.dump(),"post-service state");
    for (unsigned split=1;split<=28;++split) {
        check(observe(a.step(split))==observe(b.step(split)), "split service");
        check(a.dump()==b.dump(), "split state");
    }
    for (bool store:{false,true})
        check(a.fault(store)==b.fault(store),"vector fault");
    trial->profile_frame(3);
    std::printf("calls=%u cpu_ns=%llu\n",n,elapsed);
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
