// VINSERTPS control, precise input masks and grouped execution.
#include "cpu/cold_compiler.hpp"
#include "cpu/cold_trace.hpp"
#include "cpu/fex_memory.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <stdexcept>
#include <string_view>

using namespace ps5::cpu;
namespace {
constexpr uint64_t code=0x180000, page=4096, data=0x200000, last=data+page-4;
constexpr auto forever=std::chrono::steady_clock::time_point::max();
void check(bool ok,const char* why) { if (!ok) throw std::runtime_error(why); }

using Lane=std::array<uint32_t,4>;
using Half=std::array<Lane,16>;
constexpr uint32_t scalar=0x7f800001; // Signaling NaN payload
enum Address { reg, base, indexed, relative };
struct Form { unsigned dst,lhs,rhs; Address address{}; };
constexpr Form forms[]{
    {2,0,1},{8,8,9},{9,8,9},{8,15,15},{15,15,15},
    {9,9,0,base},{12,13,0,indexed},{15,8,0,relative}
};

unsigned encode(uint8_t* p,Form f,unsigned imm,uint64_t pc=0) {
    const auto begin=p;
    *p++=0xc4;
    *p++=0xe3 ^ ((f.dst>>3)<<7) ^ (f.address==indexed?0x60:(f.rhs>>3)<<5);
    *p++=0x79 ^ (f.lhs<<3);
    *p++=0x21;
    *p++=((f.dst&7)<<3) | (f.address==reg?0xc0|(f.rhs&7):
                          f.address==base?7:f.address==indexed?0x44:5);
    if (f.address==indexed) { *p++=0x88; *p++=0xfd; } // R8+R9*4-3
    if (f.address==relative) {
        int32_t disp=last-(pc+10);
        std::memcpy(p,&disp,4);
        p+=4;
    }
    *p++=imm;
    return p-begin;
}

void controls() {
    cold::Compiler owner;
    FexMemory memory;
    auto* text=memory.map(code,9*page,5);
    auto* ram=memory.map(data,page,4);
    std::memcpy(ram+page-4,&scalar,4);
    Half seed{};
    for (unsigned r=0;r<16;++r)
        for (unsigned i=0;i<4;++i) seed[r][i]=0x7f800001+r*4+i;
    std::array<uint64_t,16> regs{};
    regs[7]=last;
    regs[8]=last-5;
    regs[9]=2;
    const auto before=regs;
    uint8_t cancel{};
    unsigned offset=0;
    for (auto f:forms) for (unsigned imm=0;imm<256;++imm) {
        const auto pc=code+offset;
        const auto n=encode(text+offset,f,imm,pc);
        text[offset+n]=0xcc;
        offset+=16;
        auto lo=seed,hi=seed,want=seed,upper=seed;
        const unsigned lane=(imm>>4)&3;
        want[f.dst]=seed[f.lhs];
        want[f.dst][lane]=f.address==reg?seed[f.rhs][imm>>6]:scalar;
        upper[f.dst]={};
        uint16_t needed{};
        for (unsigned i=0;i<4;++i) {
            if (imm&(1u<<i)) want[f.dst][i]=0;
            else if (i!=lane) needed|=1u<<f.lhs;
            else if (f.address==reg) needed|=1u<<f.rhs;
        }
        arm_native::Bank bank{regs.data(),lo.data(),hi.data(),pc,1,0,0x8d7,0x1fa0,false};
        cold::VectorInputs inputs{};
        auto run=[&] { return owner.run(memory,bank,0,0,cancel,nullptr,&inputs); };
        if (needed) {
            check(!run() && inputs.request==needed && bank.pc==pc && bank.left==1 &&
                  lo==seed && hi==seed && !bank.dirty,"incorrect lazy sources");
            inputs={needed};
        }
        check(!run() && !inputs.request && bank.pc==pc+n && !bank.left && bank.dirty==(1u<<f.dst) &&
              lo==want && hi==upper && regs==before && bank.flags==0x8d7 && bank.mxcsr==0x1fa0,
              "selector, upper lanes or alias");
    }

    constexpr uint8_t bad[][8]{
        {0xc4,0xe3,0xf9,0x21,0xc1,0}, {0xc4,0xe3,0x7d,0x21,0xc1,0}, // W,L
        {0xc4,0xe3,0x78,0x21,0xc1,0}, {0xc4,0xe2,0x79,0x21,0xc1,0}, // pp,map
        {0xc4,0xa3,0x79,0x21,0xc1,0}, {0xc4,0xe3,0x79,0x22,0xc1,0} // X,pinsrd
    };
    std::memcpy(text+offset,bad,sizeof(bad));
    std::memcpy(text+9*page-5,text,5); // missing imm8
    auto denied=[&](uint64_t pc) {
        auto lo=seed,hi=seed;
        arm_native::Bank bank{regs.data(),lo.data(),hi.data(),pc,1,0,0x8d7,0x1fa0,false};
        check(owner.run(memory,bank,0,0,cancel) && bank.pc==pc && bank.left==1 &&
              !bank.dirty && lo==seed && hi==seed,"partial rejected insert");
    };
    for (unsigned i=0;i<std::size(bad);++i) denied(code+offset+i*8);
    denied(code+9*page-5);
    // A fully masked destination still owes a complete four-byte read.
    constexpr auto masked=code+(5*256+255)*16;
    ++regs[7];
    denied(masked);
    --regs[7];
    memory.fence_gpu_pages(std::array{GpuWriteRange{last+3,1}});
    denied(masked);
}

void grouped() {
    cold::Compiler owner;
    FexMemory memory;
    auto* text=memory.map(code,page,5);
    // Fourteen seven-word inserts exceed the emitter capacity with all
    // cancellation exits. Verify that it ends a run before overflowing.
    for (unsigned i=0;i<14;++i) encode(text+6*i,{i,14,15},6);
    text[84]=0xcc;
    std::array<uint64_t,16> regs{};
    for (unsigned n=1;n<=14;++n) {
        Half lo{},hi{};
        lo[14][3]=4;
        lo[15][0]=1;
        for (auto& v:hi) v.fill(~0u);
        auto low=lo,upper=hi;
        for (unsigned i=0;i<n;++i) { low[i]={1,0,0,4}; upper[i]={}; }
        // Set cancellation by committing instruction n itself.
        auto& cancel=*reinterpret_cast<uint8_t*>(&lo[n-1][0]);
        arm_native::Bank bank{regs.data(),lo.data(),hi.data(),code,14,0,3,0,false,0x4000};
        cold::VectorInputs vectors{0x8000};
        check(!owner.run(memory,bank,0,0,cancel,nullptr,&vectors) && !vectors.request &&
              bank.dirty==(0x4000|((1u<<n)-1)) && bank.pc==code+6*n && bank.left==14-n &&
              lo==low && hi==upper,"grouped cancellation, dirty mask or lane state");
    }
    const auto& links=owner.links();
    check(links.vector_plans==2 && links.vector_planned==14 && links.vector_cuts==12 &&
          links.vector_runs==4 && links.invocations==16,"bounded grouping");
}

struct Sink final : cold::Trace {
    void interval(const char*,uint64_t,uint64_t) override {}
    void miss(uint64_t,const char*,uint64_t) override {}
    ~Sink() override { cold::observer=nullptr; }
};

// Timed span starts with two loads, then only register VINSERTPS until
// one observation store and INT3. Verify the full written YMM.
void benchmark(Engine& cpu) {
    constexpr uint8_t loads[]{0xc5,0x7e,0x6f,7,0xc5,0x7e,0x6f,0x4f,32};
    constexpr uint8_t end[]{0xc5,0x7e,0x7f,6,0xcc};
    constexpr unsigned n=128;
    std::array<uint8_t,sizeof(loads)+6*n+sizeof(end)> image{};
    std::copy_n(loads,sizeof(loads),image.begin());
    for (unsigned i=0;i<n;++i) encode(image.data()+sizeof(loads)+6*i,{8,8,9},(i*37)&0xf0);
    std::copy_n(end,sizeof(end),image.end()-sizeof(end));
    const std::array<uint32_t,16> seed{1,2,3,4,5,6,7,8,scalar,10,11,12,13,14,15,16};
    using Bytes=std::array<uint8_t,32>;
    const Registers initial{.rip=code,.rdi=data,.rsi=data+64};
    auto oracle=unicorn();
    for (auto* e:{oracle.get(),&cpu}) {
        e->map(code,page,5);
        e->map(data,page,6);
        e->write(code,image);
        e->write(data,std::bit_cast<std::array<uint8_t,64>>(seed));
        e->create(initial);
    }
    check(oracle->run(0,n+4,forever).reason==Reason::service,"reference insert stream");
    Bytes expected{};
    oracle->read(data+64,expected);
    auto run=[&] {
        cpu.reset_thread(0,initial);
        const auto begin=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        const auto e=cpu.run(0,n+4,forever);
        const auto elapsed=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-begin;
        Bytes actual{};
        cpu.read(data+64,actual);
        check(e.reason==Reason::service && e.trap_pc==code+image.size()-1 && expected==actual,
              "insert stream or differential");
        return elapsed;
    };
    const auto first=run();
    cpu.profile_frame(1);
    std::array<uint64_t,31> samples{};
    for (auto& t:samples) t=run();
    cpu.profile_frame(2);
    std::sort(samples.begin(),samples.end());
    std::printf("inserts=%u first_cpu_ns=%llu warm_cpu_ns=%llu\n",n,first,samples[15]);
}
}

int main(int argc,char** argv) try {
    Sink sink;
    if (argc==2 && std::string_view(argv[1])=="--diagnose") cold::observer=&sink;
    auto cpu=fexcore();
    check(arm_native_active(*cpu),"cold compiler inactive");
    if (argc==1) {
        controls();
        grouped();
    }
    benchmark(*cpu);
} catch (const std::exception& e) {
    std::fprintf(stderr,"cold_insertps %s\n",e.what());
    return std::string_view(e.what())=="unicorn_host_cache_unavailable"?77:1;
}
