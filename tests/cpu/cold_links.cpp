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

void saturation() {
    Fixture f(0);
    // A chain of short JMPs. Stop by budget so no sentinel consumes a slot.
    for (unsigned i=0;i<64;i+=2) {
        f.text[i]=0xeb;
        f.text[i+1]=0;
    }
    uint64_t regs[16]{};
    uint8_t cancel{};
    auto run=[&](cold::Compiler& c, unsigned start, unsigned count, unsigned retired) {
        arm_native::Bank bank{regs,nullptr,nullptr,code+2*start,count,0,2,0,false};
        check(c.run(f.memory,bank,0,0,cancel)==(retired<count),"wrong pressure handoff");
        check(bank.pc==code+2*(start+retired) && bank.left==count-retired,"pressure changed bank");
    };
    cold::Compiler c(cold::Compiler::Limits{4,4096});
    run(c,0,2,2);
    run(c,0,5,4); // Both hot nodes survive, including the link from 0 to 1.
    const auto& row=c.links();
    check(row.index_full==1 && !row.slab_full,"index pressure misclassified");
    const auto hits=row.direct_hits, misses=row.direct_misses;
    run(c,4,1,1);
    run(c,0,3,3);
    check(row.direct_hits==hits+1 && row.direct_misses==misses+1,
          "lost hot link or followed evicted destination");
    run(c,3,1,0);
    f.text[7]=2;
    f.memory.bump_text_epoch();
    arm_native::Bank bank{regs,nullptr,nullptr,code+6,1,0,2,0,false};
    check(!c.run(f.memory,bank,0,0,cancel) && bank.pc==code+10 && !bank.left,
          "stale retry after text change");

    cold::Compiler small(cold::Compiler::Limits{32,64});
    bank.pc=code+12;
    bank.left=20;
    check(small.run(f.memory,bank,0,0,cancel) && bank.left && bank.left<20 &&
          small.links().slab_full==1 && !small.links().index_full,"missing slab handoff");
    const auto retry=bank.pc;
    bank.left=1;
    cancel=1;
    check(!small.run(f.memory,bank,0,0,cancel) && bank.pc==retry && bank.left==1,
          "cancelled recovery ran guest code");
    cancel=0;
    check(!small.run(f.memory,bank,0,0,cancel) && bank.pc==retry+2 && !bank.left,
          "slab did not recover");
    run(small,6,2,2);

    // Reuse the indirect source, then evict both one-shot destinations.
    f.text[0]=0xff;
    f.text[1]=0xe2; // JMP RDX
    f.memory.bump_text_epoch();
    cold::Compiler indirect(cold::Compiler::Limits{4,4096});
    auto jump=[&](unsigned n) {
        regs[2]=code+2*n;
        arm_native::Bank b{regs,nullptr,nullptr,code,2,0,2,0,false};
        check(!indirect.run(f.memory,b,0,0,cancel) && !b.left && b.pc==regs[2]+2,
              "stale indirect target");
    };
    jump(6);
    jump(7);
    run(indirect,8,2,1);
    jump(6);
    jump(6);
    check(indirect.links().indirect_misses==3 && indirect.links().indirect_hits==1,
          "polymorphic link survived destination eviction");
}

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
    saturation();
    for (unsigned sites : {0,1,2,32}) branches(sites,bench);
    handoff(bench);
    stack_guards();
} catch (const std::exception& e) {
    std::fprintf(stderr,"cold_links %s\n",e.what());
    return 1;
}
