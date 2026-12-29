// Exercise the production cold owner, including the grant clear before a
// synthetic scalar callback. No guest addresses are emitted by this fixture.
#include "cpu/cold_compiler.hpp"
#include "cpu/cold_trace.hpp"
#include "cpu/fex_memory.hpp"
#include "cpu/native_service_text.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string_view>

using namespace ps5::cpu;
namespace {
struct Sink final : cold::Trace {
    void interval(const char*,uint64_t,uint64_t) override {}
    void miss(uint64_t,const char*,uint64_t) override {}
};
constexpr uint64_t code=0x180000, page=4096, base=code+4*page;
constexpr uint64_t sp=base+2*page, slot=sp, call=code+32, plt=code+64, trap=code+96;
void check(bool ok,const char* why) { if (!ok) throw std::runtime_error(why); }

void exercise() {
    FexMemory mem;
    auto* text=mem.map(code,page,5);
    auto* ram=mem.map(base,3*page,6);
    // MOV RAX,[RDI] / MOV [RDI+8],RAX / VMOVAPS XMM2,[RDI] / PUSH RAX / POP RDX
    constexpr uint8_t body[]{0x48,0x8b,7,0x48,0x89,0x47,8,0xc5,0xf8,0x28,0x17,0x50,0x5a,0xcc};
    std::memcpy(text,body,sizeof(body));
    ram[0]=17;
    // CALL plt / MOV RAX,[RSP-8] / INT3. The resumed load must check
    // the stack window again even though the prior CALL warmed it.
    constexpr uint8_t service[]{0xe8,27,0,0,0,0x48,0x8b,0x44,0x24,0xf8,0xcc};
    text[30]=0x8b; text[31]=7; // MOV EAX,[RDI] before CALL
    std::memcpy(text+32,service,sizeof(service));
    text[64]=0xff;
    text[65]=0x25;
    constexpr int32_t delta=slot-(plt+6);
    std::memcpy(text+66,&delta,4);
    std::memcpy(ram+slot-base,&trap,8);
    text[96]=0xcc;
    text[97]=0xc3;
    // Two scalar reads and a vector read use the same page. A subsequent
    // scalar store must still obtain an independent write proof.
    constexpr uint8_t lanes[]{0x8b,7,0x8b,0x57,4,0xc5,0xf8,0x28,7,0x89,0x57,8,0xcc};
    constexpr uint8_t cross[]{0x8b,7,0x8b,0x97,0xfe,0x0f,0,0,0xcc};
    std::memcpy(text+128,lanes,sizeof(lanes));
    std::memcpy(text+160,cross,sizeof(cross));
    std::array<uint64_t,16> regs{};
    std::array<uint8_t,256> lo{},hi{};
    uint8_t cancel{};
    cold::Compiler owner;
    check(owner.active(),"cold owner unavailable");
    auto run=[&](uint64_t pc, bool bridge, uint64_t exit, unsigned n,
                 uint64_t address=base, uint64_t rsp=sp) {
        regs[7]=address;
        regs[4]=rsp;
        arm_native::Bank bank{regs.data(),lo.data(),hi.data(),pc,8,0,2,0,false};
        check(owner.run(mem,bank,0,0,cancel)==bridge && bank.pc==exit && bank.left==8-n,
              "memory boundary");
    };
    for (unsigned frame:{1,2}) {
        run(code,false,code+13,5);
        check(regs[0]==17 && regs[2]==17 && ram[8]==17 && lo[32]==17 && regs[4]==sp,
              "memory result");
        owner.report(frame);
    }
    run(code,true,code+7,2,base+1);
    run(code+11,true,code+11,0,base,sp-1);
    owner.report(3);
    ram[8]=0x5a;
    mem.protect(base,page,4);
    run(code,true,code+3,1);
    check(ram[8]==0x5a,"denied store used a read proof");
    owner.report(4);
    mem.fence_gpu_pages(std::array{GpuWriteRange{base,1}});
    run(code,true,code,0);
    owner.report(5);
    mem.release_gpu_pages();
    mem.protect(base,page,6);

    for (unsigned frame:{6,7,8}) {
        bool accept=frame==6;
        if (frame==8) mem.fence_gpu_pages(std::array{GpuWriteRange{slot,8}});
        NativeScalarService policy{.max_calls=1};
        arm_native::ScalarRun scalar{policy,8,&accept,[](auto& s, uint64_t jump, uint64_t table,
                                                       uint64_t stub, uint64_t rsp, uint8_t*) {
            check(jump==plt && table==slot && stub==trap && rsp==sp-8,"scalar arguments");
            s.target=call+5;
            return *static_cast<bool*>(s.owner);
        }};
        regs[4]=sp;
        arm_native::Bank bank{regs.data(),lo.data(),hi.data(),call,8,0,2,0,true};
        check(owner.run(mem,bank,0,0,cancel,&scalar)==(frame==8) &&
              bank.pc==(accept?call+10:frame==7?trap:plt) && regs[4]==(accept?sp:sp-8) &&
              policy.completed==accept && (!accept || regs[0]==call+5),"service handoff");
        owner.report(frame);
    }
    // The pending GPU page is unrelated. A read on the input is proved
    // only for reads, yet the store can still obtain RW rights separately.
    ram[4]=0x42;
    run(code+128,false,code+140,4);
    check(ram[8]==0x42 && lo[4]==0x42,"write upgrade");
    owner.report(9);
    mem.release_gpu_pages();
    mem.protect(base,page,4);
    ram[4]=0x83;
    run(code+128,true,code+137,3);
    check(ram[8]==0x42 && lo[4]==0x83 && regs[2]==0x83,"read grant escalated");
    owner.report(10);

    // Change the data epoch inside a scalar callback. The otherwise valid
    // continuation must refuse even its first read after that handoff.
    NativeScalarService policy{.max_calls=1};
    arm_native::ScalarRun scalar{policy,8,&mem,[](auto& s,auto...) {
        static_cast<FexMemory*>(s.owner)->watch_gpu_reads(std::array{GpuWriteRange{base,1}});
        s.target=code+128;
        return true;
    }};
    regs[4]=sp;
    arm_native::Bank bank{regs.data(),lo.data(),hi.data(),call-2,8,0,2,0,true};
    check(owner.run(mem,bank,0,0,cancel,&scalar) && bank.pc==code+128 && bank.left==8 &&
          policy.completed==1,"read grant escaped service");
    owner.report(11);
    mem.watch_gpu_reads({});
    mem.protect(base+page,page,FexMemory::gpu_only);
    run(code+160,true,code+162,1);
    check(regs[2]==0x83,"cross-page register change");
    owner.report(12);
    mem.unmap_data(base,page,[]{});
    run(code+128,true,code+128,0);
    auto* replacement=mem.map(base,page,4);
    replacement[0]=0x41;
    replacement[4]=0x9c;
    run(code+128,true,code+137,3);
    check(regs[0]==0x41 && regs[2]==0x9c && !replacement[8],"stale remapped read");
    owner.report(13);
}

void benchmark(bool ro, bool copy) {
    FexMemory mem;
    auto* text=mem.map(code,page,5);
    mem.map(base,page,ro?4:6)[0]=31;
    // The destination aliases the source's four-slot grant index.
    constexpr uint64_t out=base+4*page;
    auto* dst=mem.map(out,page,6);
    // One load per iteration, either in one owner or across 4096 calls.
    constexpr uint8_t body[]{0x8b,7,0x83,0xe9,1,0x75,0xf9,0xcc};
    constexpr uint8_t move[]{0x8b,7,0x89,6,0x83,0xe9,1,0x75,0xf7,0xcc};
    if (copy) std::memcpy(text,move,sizeof(move));
    else std::memcpy(text,body,sizeof(body));
    for (bool split:{false,true}) {
        cold::Compiler owner;
        uint64_t regs[16]{};
        regs[7]=base;
        regs[6]=out;
        uint8_t cancel{};
        auto batch=[&] {
            auto start=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
            for (unsigned i=0;i<(split?4096:1);++i) {
                regs[1]=split?1:4096;
                arm_native::Bank bank{regs,nullptr,nullptr,code,(3+copy)*regs[1],0,2,0,false};
                check(!owner.run(mem,bank,0,0,cancel) && regs[0]==31 && !regs[1] &&
                      bank.pc==code+(copy?9:7) && !bank.left,"benchmark exit");
            }
            return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-start;
        };
        batch();
        std::array<uint64_t,31> times{};
        for (auto& t:times) t=batch();
        std::sort(times.begin(),times.end());
        check(*dst==(copy?31:0),"copy result");
        std::printf("trace=%d split=%d ro=%d copy=%d median_cpu_ns=%llu p95_cpu_ns=%llu\n",
                    cold::trace_enabled(),split,ro,copy,times[15],times[29]);
        owner.report(1);
    }
}
}

int main(int argc,char** argv) try {
    Sink sink;
    if (argc>1 && std::string_view(argv[1])=="--trace") cold::observer=&sink;
    if (argc>1 && std::string_view(argv[argc-1])=="--bench") {
        benchmark(false,false);
        benchmark(true,false);
        benchmark(true,true);
    } else exercise();
    cold::observer=nullptr;
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
