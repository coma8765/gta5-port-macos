// Compare linked and unlinked runs on the same emitted leaves.
#include "cpu/cold_compiler.hpp"
#include "cpu/fex_memory.hpp"
#include "cpu/native_threads.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string_view>

using namespace ps5::cpu;
namespace {
constexpr uint64_t code=0x180000, first=code+64, stack=0x200000, sp=stack+4096;
constexpr unsigned rounds=8192;

void check(bool ok, const char* reason) { if (!ok) throw std::runtime_error(reason); }
struct Fixture {
    FexMemory memory;
    uint8_t* text=memory.map(code,4096,5);
    uint8_t* ram=memory.map(stack,4096,6);
    unsigned sites;
    explicit Fixture(unsigned n) : sites(n) {
        // ADD EAX,1 or CALL RDX, SUB ECX,1, JNZ entry, INT3
        constexpr uint8_t direct[]{0x83,0xc0,1,0x83,0xe9,1,0x75,0xf8,0xcc};
        constexpr uint8_t indirect[]{0xff,0xd2,0x83,0xe9,1,0x75,0xf9,0xcc};
        if (!sites) std::memcpy(text,direct,sizeof(direct));
        else std::memcpy(text,indirect,sizeof(indirect));
        for (unsigned i=0; i<sites; ++i) {
            // MOV EDX,next, ADD EAX,1, RET
            const uint32_t next=first+16*((i+1)%sites);
            uint8_t target[]{0xba,0,0,0,0,0x83,0xc0,1,0xc3};
            std::memcpy(target+1,&next,4);
            std::memcpy(text+64+16*i,target,sizeof(target));
        }
    }
    void run(cold::Compiler& compiler, uint64_t n, uint64_t expected=1) {
        uint64_t regs[16]{0,n,first,0,sp};
        uint8_t cancel{};
        arm_native::Bank bank{regs,nullptr,nullptr,code,6*n+1,0,2,0,false};
        check(!compiler.run(memory,bank,0,0,cancel),"unexpected checked call");
        check(bank.pc==code+(sites?7:8) && bank.left==(sites?1:3*n+1) && bank.flags==0x46 &&
              regs[0]==n*expected && !regs[1] && regs[4]==sp,"link changed state");
        if (sites) {
            uint64_t saved{};
            std::memcpy(&saved,ram+4088,8);
            check(saved==code+2 && regs[2]==first+(n%sites)*16,"indirect target or CALL push");
        }
    }
};

using Samples=std::array<uint64_t,31>;
void report(const char* name, bool linked, Samples samples) {
    std::sort(samples.begin(),samples.end());
    std::printf("case=%s linked=%d median_ns=%llu p95_ns=%llu\n",name,int(linked),samples[15],samples[29]);
}

void branches(unsigned sites, bool benchmark) {
    Fixture f(sites);
    cold::Compiler plain(false), linked(true,false);
    check(plain.active() && linked.active(),"no JIT backing");
    f.run(plain,rounds);
    f.run(linked,rounds);
    const auto& row=linked.links();
    check(row.owner_runs==1 && !row.checked && !plain.links().direct_hits &&
          !plain.links().indirect_hits,"unlinked control used a link");
    if (!sites)
        check(row.invocations==1 && row.direct_hits==rounds-1 &&
              plain.links().invocations==rounds,"backedge returned to owner");
    else {
        const auto misses=sites<=2 ? 2*sites : rounds+sites;
        check(row.indirect_misses==misses && row.indirect_hits==2*rounds-misses &&
              row.direct_hits && row.direct_misses,"unexpected polymorphic cache result");
    }
    if (!benchmark) return;
    Samples times[2];
    for (unsigned i=0; i<times[0].size(); ++i) {
        for (unsigned mode : {i%2,1-i%2}) {
            const auto start=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
            f.run(mode?linked:plain,rounds);
            times[mode][i]=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-start;
        }
    }
    const auto* name=!sites?"direct":sites==1?"call":sites==2?"alternating":"diverse";
    report(name,false,times[0]);
    report(name,true,times[1]);
}

void handoff(bool benchmark) {
    Fixture f(1), remapped(1);
    cold::Compiler plain(false), linked(true,false);
    arm_native::Worker a,b;
    Samples times[2];
    for (unsigned i=0; i<times[0].size(); ++i) {
        for (unsigned mode : {i%2,1-i%2}) {
            auto& c=mode?linked:plain;
            const auto start=clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
            auto prepare=[&] {
                f.text[64+7]=1;
                f.memory.bump_text_epoch();
                f.run(c,4);
            };
            a.invoke(prepare);
            const auto before=c.links().recompiled;
            auto change=[&] {
                f.text[64+7]=5;
                f.memory.bump_text_epoch();
                f.run(c,4,5);
            };
            b.invoke(change);
            check(c.links().recompiled>before,"stale link after worker transfer");
            times[mode][i]=clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW)-start;
        }
    }
    remapped.run(linked,4); // Same guest PCs, completely different backing.
    if (benchmark) {
        report("handoff_wall",false,times[0]);
        report("handoff_wall",true,times[1]);
    }
}

void stack_guards() {
    Fixture f(1);
    cold::Compiler c;
    uint64_t regs[16]{0,0,first,0,sp};
    uint8_t cancel{};
    arm_native::Bank bank{regs,nullptr,nullptr,code,3,0,2,0,false};
    f.memory.protect(stack,4096,4);
    check(c.run(f.memory,bank,0,0,cancel) && bank.pc==code && bank.left==3 &&
          regs[4]==sp && !f.ram[4088],"CALL committed without stack rights");
    f.memory.protect(stack,4096,6);
    // Direct CALL to first, stop at the callee, then RET to INT3.
    constexpr uint8_t call[]{0xe8,59,0,0,0,0xcc};
    std::memcpy(f.text,call,sizeof(call));
    f.memory.bump_text_epoch();
    check(!c.run(f.memory,bank,first,0,cancel) && bank.pc==first && bank.left==2 &&
          regs[4]==sp-8,"direct call did not stop at target");
    bank.left=4;
    check(!c.run(f.memory,bank,0,0,cancel) && bank.pc==code+5 && bank.left==1 &&
          regs[4]==sp && regs[0]==1,"RET did not restore stack");
    bank.pc=first+8;
    check(c.run(f.memory,bank,0,0,cancel) && bank.pc==first+8 && bank.left==1 &&
          regs[4]==sp,"RET advanced on missing stack");
}
}

int main(int argc,char** argv) try {
    const bool bench=argc==2 && std::string_view(argv[1])=="--benchmark";
    for (unsigned sites : {0,1,2,32}) branches(sites,bench);
    handoff(bench);
    stack_guards();
} catch (const std::exception& e) {
    std::fprintf(stderr,"cold_links %s\n",e.what());
    return 1;
}
