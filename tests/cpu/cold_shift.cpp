// Check native register ownership and all immediate counts independently
// of the signed full-engine differential in fex_shift.cpp.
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
constexpr uint64_t code=0x180000, page=4096;
constexpr auto forever=std::chrono::steady_clock::time_point::max();
void check(bool ok,const char* why) { if (!ok) throw std::runtime_error(why); }

// 256 selects D1, whose count is implicitly one.
unsigned emit(uint8_t* p,unsigned bits,unsigned group,unsigned count,unsigned dst) {
    const auto begin=p;
    if (bits==64 || dst>=8) *p++=0x40 | (bits==64?8:0) | (dst>>3);
    *p++=count==256?0xd1:0xc1;
    *p++=0xc0 | (group<<3) | (dst&7);
    if (count!=256) *p++=count;
    *p=0xcc;
    return p-begin;
}

// Single-bit steps avoid shifting by the width and give the last
// carry and overflow directly, including TCG's undefined flag values.
uint64_t reference(uint64_t input,unsigned bits,unsigned group,unsigned count,uint32_t& flags) {
    const uint64_t mask=UINT64_MAX>>(64-bits);
    const uint64_t sign=uint64_t(1)<<(bits-1);
    uint64_t value=input&mask;
    const auto n=count==256 ? 1 : count&(bits-1);
    for (unsigned i=0;i<n;++i) {
        const auto prior=value;
        const bool carry=prior&(group==4?sign:1);
        if (group==4) value=(prior<<1)&mask;
        else value=(prior>>1) | (group==7?prior&sign:0);
        flags=(flags&~0x8d5) | carry | (((prior^value)&sign)?0x800:0) |
              (value&sign?0x80:0) | (!value?0x40:0) | (std::popcount(uint8_t(value))%2?0:4);
    }
    return value;
}

void direct() {
    cold::Compiler owner;
    FexMemory memory;
    auto* text=memory.map(code,4*page,5);
    constexpr uint8_t refused[][8]{
        {0xc1,0x20,2}, {0x48,0xd1,0x3f}, {0xc1,0xf0,2}, {0xc1,0xc0,1}, // memory, /6, rotate
        {0xc0,0xe0,1}, {0x66,0xd1,0xe0}, {0xd3,0xe0}, {0xf0,0xd1,0xe0}, {0x48,0x48,0xd1,0xe0}
    };
    std::memcpy(text,refused,sizeof(refused));
    text[4*page-2]=0xc1;
    text[4*page-1]=0xe0;
    uint8_t cancel{};
    for (unsigned i=0;i<=std::size(refused);++i) {
        std::array<uint64_t,16> regs{};
        regs.fill(0x123456789abcdef0);
        const auto before=regs;
        const auto pc=code+(i==std::size(refused)?4*page-2:8*i);
        arm_native::Bank bank{regs.data(),nullptr,nullptr,pc,1,0,0xad7,0,false};
        check(owner.run(memory,bank,0,0,cancel) && regs==before && bank.flags==0xad7 &&
              bank.left==1 && bank.pc==pc,"declined shift changed state");
    }
    unsigned offset=126; // Exercise page-straddling encodings.
    constexpr uint64_t inputs[]{0,1,3,0x7fffffff,0x80000000,0x7fffffffffffffff,
                                0x8000000000000000,0xffffffffffffffff,0x52a480f0a5c3114d};
    for (unsigned bits:{32,64}) for (unsigned group:{4,5,7}) for (unsigned c=0;c<=256;++c) {
        const unsigned reg=c%16;
        const auto size=emit(text+offset,bits,group,c,reg);
        for (auto value:inputs) {
            std::array<uint64_t,16> regs{};
            regs.fill(0xdeadcafe);
            regs[reg]=value | (bits==32?0xaffe000000000000ull:0);
            auto expected=regs;
            uint32_t flags=value&1?0xad7:0x202;
            arm_native::Bank bank{regs.data(),nullptr,nullptr,code+offset,1,0,flags,0,false};
            expected[reg]=reference(regs[reg],bits,group,c,flags);
            check(!owner.run(memory,bank,0,0,cancel) && bank.pc==code+offset+size &&
                  !bank.left && regs==expected && bank.flags==flags,"direct shift or flags");
        }
        offset+=8;
    }
}

struct Sink final : cold::Trace {
    void interval(const char*,uint64_t,uint64_t) override {}
    void miss(uint64_t,const char*,uint64_t) override {}
    ~Sink() override { cold::observer=nullptr; }
};

void benchmark(Engine& cpu) {
    constexpr unsigned n=192;
    constexpr unsigned groups[]{4,5,7};
    constexpr uint64_t value=0x9a78f069c52301ff;
    std::array<uint8_t,8*n> image{};
    std::array<uint64_t,n> expected{}, traps{};
    for (unsigned i=0;i<n;++i) {
        const auto bits=i%2?64u:32u;
        const auto group=groups[i/2%3];
        const auto k=i/6;
        const auto count=k==1?256:k*(bits/32);
        traps[i]=code+8*i+emit(image.data()+8*i,bits,group,count,0);
        uint32_t flags{};
        expected[i]=reference(value,bits,group,count,flags);
    }
    cpu.map(code,page,5);
    cpu.write(code,image);
    const auto id=cpu.create({});
    auto run=[&] {
        const auto begin=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        for (unsigned i=0;i<n;++i) {
            cpu.reset_thread(id,{.rip=code+8*i,.rax=value});
            const auto e=cpu.run(id,2,forever);
            check(e.reason==Reason::service && e.trap_pc==traps[i] && e.state.rax==expected[i],
                  "shift benchmark state");
        }
        return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-begin;
    };
    const auto first=run();
    cpu.profile_frame(1);
    std::array<uint64_t,15> samples{};
    for (auto& t:samples) t=run();
    cpu.profile_frame(2);
    std::sort(samples.begin(),samples.end());
    std::printf("shifts=%u first_cpu_ns=%llu warm_cpu_ns=%llu\n",n,first,samples[7]);
}
}

int main(int argc,char** argv) try {
    Sink sink;
    if (argc==2 && std::string_view(argv[1])=="--diagnose") cold::observer=&sink;
    auto cpu=fexcore();
    check(arm_native_active(*cpu),"cold compiler inactive");
    if (argc==2) benchmark(*cpu);
    else direct();
} catch (const std::exception& e) {
    std::fprintf(stderr,"cold_shift %s\n",e.what());
    return std::string_view(e.what())=="unicorn_host_cache_unavailable"?77:1;
}
