// Compare linked and unlinked runs on the same emitted leaves.
#include "cpu/cold_compiler.hpp"
#include "cpu/fex_memory.hpp"
#include "cpu/native_threads.hpp"
#include <algorithm>
#include <bit>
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
    check(c.active(),"no JIT backing");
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

    // One retained branch with links to both a checked and a service
    // boundary. Neither destination owns an executable entry.
    constexpr uint8_t body[]{0x83,0xf9,0,0x74,1,0x9f,0xcc};
    std::memcpy(f.text,body,sizeof(body));
    f.memory.bump_text_epoch();
    cold::Compiler fixed(cold::Compiler::Limits{4,4096});
    auto boundary=[&](unsigned n) {
        regs[1]=n;
        arm_native::Bank b{regs,nullptr,nullptr,code,4,0,2,0,false};
        check(fixed.run(f.memory,b,0,0,cancel)==bool(n) && b.pc==code+(n?5:6) && b.left==2,
              "reclaimed boundary changed handoff");
    };
    boundary(0);
    boundary(1);
    // The jump from slot 8 to 9 misses before the full index rejects slot 9.
    run(fixed,8,2,1);
    check(fixed.links().direct_misses==3 && fixed.links().index_full==1,
          "missing direct miss at index saturation");
    boundary(0);
    boundary(1);
    boundary(0);
    boundary(1);
    check(fixed.links().direct_misses==5 && fixed.links().direct_negative_hits==1 &&
          fixed.links().direct_service_hits==1,"stale or misclassified boundary link");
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

void increment() {
    Fixture f(0);
    cold::Compiler c(true,false);
    uint8_t cancel{};
    std::array<uint64_t,16> regs{};
    arm_native::Bank b{regs.data(),nullptr,nullptr,code,1,0,2,0,false};
    auto install=[&](std::initializer_list<uint8_t> bytes) {
        std::copy(bytes.begin(),bytes.end(),f.text);
        f.text[bytes.size()]=0xcc;
        f.memory.bump_text_epoch();
        b.pc=code;
        b.left=1;
    };
    auto retire=[&](unsigned length) {
        const auto before=c.links().invocations;
        check(!c.run(f.memory,b,0,0,cancel) && !b.left && b.pc==code+length &&
              c.links().invocations==before+1,"register form did not retire natively");
    };
    for (unsigned cf : {0,1}) {
        for (auto [value,flags] : std::initializer_list<std::pair<uint64_t,unsigned>>{
                {0,0}, {15,0x10}, {INT64_MAX,0x894}, {UINT64_MAX,0x54}}) {
            install({0x49,0xff,0xc7}); // INC R15
            b.flags=0xad6|cf;
            regs[15]=value;
            retire(3);
            check(regs[15]==value+1 && b.flags==(0x202|flags|cf),"INC flags");
        }
        install({0xff,0xc0});
        regs[0]=UINT64_MAX;
        b.flags=2|cf;
        retire(2);
        check(!regs[0] && b.flags==(0x56|cf),"INC EAX extension");
    }
    // INC RAX, JNZ back to INC. The final iteration wraps to zero.
    install({0x48,0xff,0xc0,0x75,0xfb});
    regs[0]=UINT64_MAX-2;
    b.flags=3;
    b.left=6;
    check(!c.run(f.memory,b,0,0,cancel) && !b.left && b.pc==code+5 &&
          !regs[0] && b.flags==0x57,"INC loop flags or retirement");

    install({0x83,0xf8,1,0x48,0xff,0xc1}); // CMP EAX,1 sets carry before INC RCX.
    regs[0]=0;
    regs[1]=UINT64_MAX;
    b.left=2;
    b.flags=2;
    check(!c.run(f.memory,b,0,0,cancel) && !b.left && b.pc==code+6 &&
          !regs[1] && b.flags==0x57,"INC lost preceding carry");

    // INC RAX, SBB ECX,0. Check entry carry across a budget cut.
    for (unsigned cf : {0,1}) {
        for (unsigned budget : {1,2}) {
            install({0x48,0xff,0xc0,0x83,0xd9,0});
            regs[0]=0;
            regs[1]=1;
            b.flags=2|cf;
            b.left=budget;
            if (budget==1) {
                check(!c.run(f.memory,b,0,0,cancel) && !b.left && b.pc==code+3 &&
                      regs[0]==1 && regs[1]==1 && b.flags==(2|cf),"INC cut before SBB");
                b.left=1;
            }
            check(!c.run(f.memory,b,0,0,cancel) && !b.left && b.pc==code+6 &&
                  regs[0]==1 && regs[1]==1-cf && b.flags==(cf?0x46u:2u),"INC to SBB carry");
        }
    }
    // INC RAX, SBB ECX,0, JMP back. The first borrow clears CF.
    install({0x48,0xff,0xc0,0x83,0xd9,0,0xeb,0xf8});
    regs[0]=0;
    regs[1]=2;
    b.flags=3;
    b.left=6;
    check(!c.run(f.memory,b,0,0,cancel) && !b.left && b.pc==code &&
          regs[0]==2 && regs[1]==1 && b.flags==2,"INC loop reused stale carry");

    // INC RAX sets ZF for SETE CL and leaves CF for SETB DL.
    for (unsigned cf : {0,1}) {
        install({0x48,0xff,0xc0,0x0f,0x94,0xc1,0x0f,0x92,0xc2});
        regs[0]=UINT64_MAX;
        regs[1]=regs[2]=0x1234;
        b.left=3;
        b.flags=2|cf;
        check(!c.run(f.memory,b,0,0,cancel) && !b.left && b.pc==code+9 &&
              !regs[0] && regs[1]==0x1201 && regs[2]==(0x1200|cf) &&
              b.flags==(0x56|cf),"INC predicate inputs");
    }

    // MOV RAX,[RSI], INC RAX, SETE CL, SBB EDX,0. Only the linked
    // compiler should fuse the load and INC before the predicate boundary.
    cold::Compiler plain(false,false);
    install({0x48,0x8b,0x06,0x48,0xff,0xc0,0x0f,0x94,0xc1,0x83,0xda,0});
    std::memset(f.ram,0xff,8);
    for (auto* owner : {&plain,&c}) {
        for (unsigned cf : {0,1}) {
            const auto tails=owner->links().load_tails;
            regs[0]=0;
            regs[1]=0x1234;
            regs[2]=1;
            regs[6]=stack;
            b.pc=code;
            b.left=3;
            b.flags=2|cf;
            check(!owner->run(f.memory,b,0,0,cancel) && !b.left && b.pc==code+9 &&
                  owner->links().load_tails==tails+(owner==&c) && !regs[0] &&
                  regs[1]==0x1201 && regs[2]==1 && b.flags==(0x56|cf),"INC load and SETE");
            b.left=1;
            check(!owner->run(f.memory,b,0,0,cancel) && !b.left && b.pc==code+12 &&
                  regs[2]==1-cf && b.flags==(cf?0x46u:2u),"INC carry after SETE");
        }
    }

    const auto before=regs;
    const auto flags=b.flags;
    for (auto bytes : {std::initializer_list<uint8_t>{0x48,0xff,0x00}, {0x66,0xff,0xc0}}) {
        install(bytes);
        check(c.run(f.memory,b,0,0,cancel) && b.pc==code && b.left==1 &&
              regs==before && b.flags==flags,"imprecise INC refusal");
    }
    install({0x48,0xff,0xc0});
    cancel=1;
    check(!c.run(f.memory,b,0,0,cancel) && b.pc==code && b.left==1 &&
          regs==before && b.flags==flags,"cancelled INC");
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

void sbb() {
    Fixture f(0);
    cold::Compiler c;
    uint8_t cancel{};
    auto install=[&](std::initializer_list<uint8_t> bytes) {
        std::copy(bytes.begin(),bytes.end(),f.text);
        f.memory.bump_text_epoch();
    };
    for (int imm : {-128,-1,0,1,127}) {
        install({0x41,0x83,0xd8,uint8_t(imm),0xcc}); // SBB R8D,imm8
        for (uint32_t x : {0u,1u,15u,16u,0x7fffffffu,0x80000000u,0xffffff80u,0xffffffffu})
            for (unsigned cf : {0u,1u}) {
                uint64_t regs[16]{};
                regs[8]=0xffffffff00000000ull|x;
                arm_native::Bank b{regs,nullptr,nullptr,code,2,0,0xad6u|cf,0,false};
                const auto before=c.links().invocations;
                check(!c.run(f.memory,b,0,0,cancel) && c.links().invocations==before+1 &&
                      b.pc==code+4 && b.left==1,"SBB native retirement");
                const int64_t diff=int64_t(x)-uint32_t(imm)-cf;
                const int64_t signed_diff=int64_t(int32_t(x))-imm-cf;
                const auto v=uint32_t(diff);
                const unsigned flags=0x202 | (diff<0) | ((std::popcount(uint8_t(v))%2==0)<<2) |
                    (((x&15)<(uint32_t(imm)&15)+cf)<<4) | ((!v)<<6) | ((v>>31)<<7) |
                    ((signed_diff<INT32_MIN || signed_diff>INT32_MAX)<<11);
                check(regs[8]==v && b.flags==flags,"SBB result or flags");
            }
    }
    // Verify in-leaf carry forwarding and owner boundaries independently.
    auto pair=[&](std::initializer_list<uint8_t> bytes, uint32_t x, unsigned cf, unsigned borrow, unsigned calls=1) {
        install(bytes);
        uint64_t regs[16]{x,1};
        arm_native::Bank b{regs,nullptr,nullptr,code,3,0,2u|cf,0,false};
        const auto before=c.links().invocations;
        check(!c.run(f.memory,b,0,0,cancel) && c.links().invocations==before+calls &&
              b.pc==code+bytes.size()-1 && b.left==1 && regs[1]==1-borrow &&
              b.flags==(borrow?0x46u:2u),"SBB block carry");
    };
    pair({0x83,0xc0,1,0x83,0xd9,0,0xcc},UINT32_MAX,0,1);
    pair({0x83,0xf8,1,0x83,0xd9,0,0xcc},0,0,1);
    pair({0x83,0xe8,1,0x83,0xd9,0,0xcc},1,1,0);
    pair({0x31,0xc0,0x83,0xd9,0,0xcc},0,1,0);
    pair({0xff,0xc8,0x83,0xd9,0,0xcc},1,1,1);
    pair({0x83,0xd8,1,0x83,0xd9,0,0xcc},0,0,1);

    pair({0xf7,0xd8,0x83,0xd9,0,0xcc},1,0,1); // NEG EAX
    pair({0xd1,0xe8,0x83,0xd9,0,0xcc},1,0,1,2); // SHR EAX,1
    pair({0x48,0x6b,0xc0,0,0x83,0xd9,0,0xcc},1,1,0,2); // IMUL RAX,RAX,0
    pair({0x0f,0x94,0xc0,0x83,0xd9,0,0xcc},0,1,1,2); // SETZ AL, CF differs from ZF
    pair({0x8b,0x00,0x83,0xd9,0,0xcc},stack,1,1,2); // X1 holds a load address

    uint64_t regs[16]{};
    arm_native::Bank b{regs,nullptr,nullptr,code,1,0,2,0,false};
    install({0x83,0xd8,1,0x83,0xd8,0,0xcc});
    check(!c.run(f.memory,b,0,0,cancel) && !b.left && b.pc==code+3 &&
          regs[0]==UINT32_MAX && b.flags==0x97,"SBB budget cut");
    // First iteration borrows, second must consume that borrow.
    install({0x83,0xd8,1,0xeb,0xfb});
    regs[0]=0;
    b.pc=code;
    b.left=4;
    b.flags=2;
    check(!c.run(f.memory,b,0,0,cancel) && b.pc==code && !b.left &&
          regs[0]==0xfffffffdu && b.flags==0x82,"SBB loop carry");
    install({0x83,0x18,1,0x48,0x83,0xd8,1,0x66,0x83,0xd8,1,0x81,0xd8,1,0,0,0});
    f.text[4094]=0x83;
    f.text[4095]=0xd8;
    for (unsigned offset : {0,3,7,11,4094}) {
        b.pc=code+offset;
        b.left=1;
        check(c.run(f.memory,b,0,0,cancel) && b.pc==code+offset && b.left==1 &&
              regs[0]==0xfffffffdu && b.flags==0x82,"SBB refusal");
    }
}

void fixed_boundaries() {
    Fixture f(0);
    // CMP ECX,0 / JE service / LAHF / INT3. Both fixed successor slots
    // end a native run, without retiring the boundary instruction.
    constexpr uint8_t body[]{0x83,0xf9,0,0x74,1,0x9f,0xcc};
    std::memcpy(f.text,body,sizeof(body));
    std::memset(f.text+64,0xcc,2048);
    f.text[16]=0xff; f.text[17]=0xe2; // JMP RDX
    f.text[4094]=0xeb; f.text[4095]=0; // JMP to missing executable page
    cold::Compiler c(true,false);
    const auto& row=c.links();
    auto run=[&](unsigned n, bool bridge, unsigned offset, unsigned left,
                 unsigned budget=4, uint64_t stop=0, uint64_t service=0) {
        uint64_t regs[16]{0x1234,n};
        uint8_t cancel{};
        arm_native::Bank bank{regs,nullptr,nullptr,code,budget,0,2,0,false};
        check(c.run(f.memory,bank,stop,service,cancel)==bridge && bank.pc==code+offset &&
              bank.left==left && bank.flags==(n?2:0x46) && regs[0]==0x1234 && regs[1]==n,
              "fixed successor changed budget, flags or resume");
    };
    run(0,false,6,2);
    run(1,true,5,2);
    run(1,false,5,0,2);
    run(1,false,5,2,4,code+5);
    run(0,false,6,2,4,0,code+6);
    check(row.direct_misses==2 && !row.direct_negative_hits && !row.direct_service_hits,
          "crossed a stop or finite budget");
    uint8_t cancel{};
    uint64_t regs[16]{0,0,code+5};
    arm_native::Bank bank{regs,nullptr,nullptr,0,1,0,2,0,false};
    for (unsigned i=0;i<2048;++i) { // Force index growth after linking.
        bank.pc=first+i;
        check(!c.run(f.memory,bank,0,0,cancel) && bank.left==1,"unexpected service charge");
    }
    run(0,false,6,2);
    run(1,true,5,2);
    check(row.direct_negative_hits==1 && row.direct_service_hits==1 && !row.direct_hits &&
          row.direct_misses==2,"boundary link lost or charged as native");
    for (unsigned i=0;i<2;++i) {
        bank.pc=code+16;
        bank.left=2;
        check(c.run(f.memory,bank,0,0,cancel) && bank.pc==code+5 && bank.left==1,
              "indirect checked target");
        bank.pc=code+4094;
        bank.left=2;
        check(!c.run(f.memory,bank,0,0,cancel) && bank.pc==code+4096 && bank.left==1,
              "missing fetch was treated as checked");
    }
    check(row.indirect_misses==2 && !row.indirect_hits && row.direct_misses==4 &&
          row.direct_negative_hits==1,"installed missing or indirect boundary");
    f.text[5]=0x90; // The same successor now contains native NOP.
    f.memory.bump_text_epoch();
    run(1,false,6,1);
    run(1,false,6,1);
    check(row.direct_hits==1 && row.direct_service_hits==2,"stale negative after rewrite");
    f.text[5]=0xcc;
    f.text[6]=0x9f;
    f.memory.bump_text_epoch();
    run(0,true,6,2);
    run(1,false,5,2);
    run(0,true,6,2);
    run(1,false,5,2);
    check(row.direct_negative_hits==2 && row.direct_service_hits==3,"stale service after rewrite");
}

// Time the owner through handoff. No checked execution or service body
// is included. The NOP control executes one extra native instruction.
void boundary_cost(const char* kind, uint8_t op) {
    Fixture f(0);
    f.text[0]=0xeb; f.text[1]=0;
    f.text[2]=op; f.text[3]=0xcc;
    cold::Compiler c(true,false);
    uint8_t cancel{};
    uint64_t regs[16]{};
    arm_native::Bank bank{regs,nullptr,nullptr,0,0,0,2,0,false};
    auto batch=[&] {
        auto start=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        for (unsigned i=0;i<rounds;++i) {
            bank.pc=code;
            bank.left=2;
            check(c.run(f.memory,bank,0,0,cancel)==(op==0x9f) &&
                  bank.pc==code+2+(op==0x90) && bank.left==(op!=0x90),"boundary result");
        }
        return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-start;
    };
    batch();
    Samples times{};
    for (auto& t:times) t=batch();
    report(kind,true,times);
    c.report(1);
}

void empty_branches() {
    FexMemory memory;
    auto* text=memory.map(code,4096,5);
    constexpr uint8_t image[]{
        0x74,6,                 // JE +8
        0x0f,0x85,2,0,0,0,     // JNE +10
        0xeb,0,                 // JMP +10
        0xeb,0xfe,              // Self-loop has budget and cancellation code.
        0x83,0xc0,1,0x75,1      // ADD EAX,1 / JNE +18 has real work.
    };
    std::memcpy(text,image,sizeof(image));
    for (bool linking:{false,true}) {
        cold::Compiler compiler(linking,false);
        check(compiler.active(),"no native branch compiler");
        uint64_t regs[16]{};
        uint8_t cancel{};
        arm_native::Bank bank{regs,nullptr,nullptr,code,2,0,0x42,0,false};
        auto run=[&](uint64_t next,uint64_t left,uint64_t stop=0,uint64_t service=0) {
            check(!compiler.run(memory,bank,stop,service,cancel) &&
                  bank.pc==code+next && bank.left==left,"direct branch exit");
        };
        run(8,1,code+8);
        run(8,1,0,code+8);
        cancel=1;
        run(8,1);
        cancel=0;
        run(10,0);
        bank.pc=code;
        bank.left=2;
        bank.flags=2;
        run(10,0);
        const auto& links=compiler.links();
        check(links.branch_elided==(linking?4:0) && links.invocations==(linking?0:4) &&
              bank.flags==2,"incorrect branch call accounting");
        bank.left=17;
        run(10,0);
        bank.pc=code+12;
        bank.left=2;
        run(18,0);
        check(regs[0]==1 && links.branch_elided==(linking?4:0) &&
              links.invocations==(linking?2:22),"elided a working leaf");
    }
}
}

int main(int argc,char** argv) try {
    if (argc==2 && std::string_view(argv[1])=="--boundaries") {
        boundary_cost("negative",0x9f);
        boundary_cost("service",0xcc);
        boundary_cost("native",0x90);
        return 0;
    }
    const bool bench=argc==2 && std::string_view(argv[1])=="--benchmark";
    saturation();
    for (unsigned sites : {0,1,2,32}) branches(sites,bench);
    handoff(bench);
    increment();
    stack_guards();
    fixed_boundaries();
    empty_branches();
    sbb();
} catch (const std::exception& e) {
    std::fprintf(stderr,"cold_links %s\n",e.what());
    return 1;
}
