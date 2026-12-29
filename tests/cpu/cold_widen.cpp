// Verify widening at the native boundary and compare complete runs to Unicorn.
#include "cpu/cold_compiler.hpp"
#include "cpu/fex_memory.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string_view>
#include <tuple>

using namespace ps5::cpu;
namespace {
constexpr uint64_t code=0x180000, data=0x100020000, page=4096, end=data+2*page;
constexpr uint64_t seed=0x1234567880008001;
constexpr auto forever=std::chrono::steady_clock::time_point::max();

void check(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }

void registers() {
    FexMemory mem;
    auto* text=mem.map(code,page,5);
    cold::Compiler owner;
    check(owner.active(),"JIT unavailable");
    std::array<uint64_t,16> regs{};
    uint8_t cancel{};
    arm_native::Bank bank{regs.data(),nullptr,nullptr,code,1,0,0x8d7,0,false};
    for (unsigned op:{0xb6,0xb7,0xbe,0xbf,0x63}) for (bool partial:{false,true})
    for (int prefix=-1;prefix<16;++prefix) for (unsigned rm=0;rm<8;++rm) {
        const unsigned rex=prefix<0 ? 0 : 0x40+prefix;
        if (op==0x63 && !(rex&8)) continue;
        if (partial && ((rex&8) || (op&1))) continue;
        const unsigned width=op==0x63 ? 4 : 1+(op&1);
        const bool high=width==1 && !rex && rm>=4;
        const auto src=high ? rm-4 : rm+((rex&1)?8:0);
        const auto dst=(src&7)+((rex&4)?8:0); // Including aliases of high bytes.
        unsigned n{};
        if (partial) text[n++]=0x66;
        if (rex) text[n++]=rex;
        if (op!=0x63) text[n++]=0x0f;
        text[n++]=op;
        text[n++]=0xc0 | ((dst&7)<<3) | rm;
        mem.bump_text_epoch();
        for (uint32_t value : {0u,0x7fff7f7fu,0x80008080u,0xffffffffu}) {
            regs.fill(seed);
            regs[src]=(seed&0xffffffff00000000ull)|value;
            auto expected=regs;
            auto raw=value>>(high?8:0);
            uint64_t result{};
            switch (op) {
                case 0xb6: result=uint8_t(raw); break;
                case 0xb7: result=uint16_t(raw); break;
                case 0xbe: result=int8_t(raw); break;
                case 0xbf: result=int16_t(raw); break;
                case 0x63: result=int32_t(raw); break;
            }
            expected[dst]=partial ? (regs[dst]&~0xffffull)|uint16_t(result)
                                  : rex&8 ? result : uint32_t(result);
            bank.pc=code;
            bank.left=1;
            check(!owner.run(mem,bank,0,0,cancel) && !bank.left && bank.pc==code+n &&
                  bank.flags==0x8d7 && regs==expected,"extension width or alias");
        }
    }
}

void boundary() {
    FexMemory mem;
    auto* text=mem.map(code,page,5);
    auto* bytes=mem.map(data,2*page,6);
    constexpr uint8_t cases[][8]{
        {0x48,0x0f,0xbf,0x3f}, // RDI <- signed word [RDI]
        {0x66,0x0f,0xbe,0x3f}, // DI <- signed byte [RDI]
        {0x66,0x0f,0xbf,0x07}, {0x66,0x48,0x0f,0xbe,0xc4},
        {0x63,0xc4}, {0x67,0x0f,0xb7,0x07}, {0xf0,0x0f,0xbe,0x07}
    };
    std::memcpy(text,cases,sizeof(cases));
    // The RIP displacement includes both the operand-size and REX prefixes.
    constexpr uint8_t relative[]{0x66,0x40,0x0f,0xbe,0x3d,0xf7,0x1f,0,0};
    std::memcpy(text+64,relative,sizeof(relative));
    mem.map(code+2*page,page,4)[64]=0xf0;
    constexpr uint8_t word[]{0x48,0x0f,0xb7,0x3f};
    std::memcpy(text+80,word,sizeof(word));
    std::memcpy(text+page-3,cases[0],3); // Missing ModRM.
    bytes[page-1]=0x80;
    bytes[page]=0xf1;
    bytes[2*page-1]=0x80;
    cold::Compiler owner;
    auto run=[&](uint64_t offset, uint64_t address, bool deny, uint64_t expected=0) {
        std::array<uint64_t,16> regs{};
        regs[7]=address;
        auto after=regs;
        if (!deny) after[7]=expected;
        uint8_t cancel{};
        arm_native::Bank bank{regs.data(),nullptr,nullptr,code+offset,1,0,0x8d7,0,false};
        check(owner.run(mem,bank,0,0,cancel)==deny && regs==after && bank.flags==0x8d7 &&
              bank.left==deny && bank.pc==code+offset+(deny?0:offset==64?9:4),"widening boundary");
    };
    for (unsigned i=2;i<std::size(cases);++i) run(i*8,data,true);
    run(page-3,data,true);
    run(0,end-1,true);
    run(8,end-1,false,((end-1)&~0xffffull)|0xff80);
    auto cross=data+page-1;
    run(0,cross,false,0xfffffffffffff180);
    run(64,seed,false,(seed&~0xffffull)|0xfff0);
    run(80,cross,false,0xf180);
    mem.fence_gpu_pages(std::array{GpuWriteRange{data+page,1}});
    run(0,cross,true);
    mem.release_gpu_pages();
    bytes[page]=1;
    run(0,cross,false,0x180);
}

void differential(Engine& cpu) {
    constexpr uint8_t body[]{
        0x83,0xfa,1,                // CMP EDX,1 sets CF
        0x66,0x0f,0xbe,0xc4,        // MOVSX AX,AH
        0x66,0x44,0x0f,0xb6,0x07,   // MOVZX R8W,byte [RDI]
        0x44,0x0f,0xbf,0x0f,        // MOVSX R9D,word [RDI]
        0x4c,0x0f,0xbf,0x1f,        // MOVSX R11,word [RDI]
        0x40,0x0f,0xbe,0xf4,        // MOVSX ESI,SPL
        0x48,0x63,0xf6,             // MOVSXD RSI,ESI
        0x0f,0xb7,0x0f,             // MOVZX ECX,word [RDI]
        0x48,0x0f,0xbe,0x3f,        // MOVSX RDI,byte [RDI]
        0x72,2,0x0f,0x0b,0xcc       // JB must skip UD2
    };
    constexpr auto entry=code+page-10; // Split the prefixed memory load.
    auto oracle=unicorn();
    for (auto* e : {oracle.get(),&cpu}) {
        e->map(code,2*page,5);
        e->map(data,2*page,6);
        e->write(entry,body);
        e->create({});
    }
    auto run=[&](Engine& e, uint64_t src, uint16_t value, unsigned cut) {
        if (src<end-1) e.write(src,std::bit_cast<std::array<uint8_t,2>>(value));
        e.reset_thread(0,{.rip=entry,.rsp=data+0x80,.rax=seed,.rdi=src,.r11=seed,
                          .rsi=seed,.rcx=seed,.r8=seed,.r9=seed});
        if (cut) check(e.run(0,cut,forever).reason==Reason::budget,"budget cut");
        auto out=e.run(0,12,forever);
        if (src==end-1) check(out.reason==Reason::fault && out.state.rip==entry+12 &&
                              out.state.r9==seed,"second byte denial");
        else check(out.reason==Reason::service && out.trap_pc==entry+sizeof(body)-1,"service");
        return std::tuple{out.trap_pc,out.fault_address,
                          std::bit_cast<std::array<uint64_t,12>>(out.state)};
    };
    for (auto src : {data,data+1,data+page-1,end-2})
        for (uint16_t value : {0,0x7fff,0x8000,0xffff})
            for (unsigned cut=0;cut<=10;++cut)
                check(run(cpu,src,value,cut)==run(*oracle,src,value,cut),"widening differential");
    cpu.profile_frame(1);
    check(run(cpu,end-1,0,0)==run(*oracle,end-1,0,0),"fault differential");
    cpu.profile_frame(2);
}

void benchmark(Engine& cpu) {
    constexpr uint8_t body[]{
        0x0f,0xbf,0x54,0x4f,0xfe, // MOVSX EDX,word [RDI+2*RCX-2]
        0x48,0x63,0xd2,           // MOVSXD RDX,EDX
        0x44,0x0f,0xb6,0xc6,      // MOVZX R8D,SIL
        0x48,0x01,0xd0,           // ADD RAX,RDX
        0x4c,0x01,0xc0,           // ADD RAX,R8
        0x83,0xe9,1,0x75,0xe9,0xcc
    };
    constexpr unsigned n=4096;
    std::array<int16_t,n> words{};
    uint64_t sum{};
    for (unsigned i=0;i<n;++i) {
        words[i]=int16_t(997*i+23);
        sum+=words[i]+0xa5;
    }
    cpu.map(code,page,5);
    cpu.map(data,2*page,6);
    cpu.write(code,body);
    cpu.write(data,std::bit_cast<std::array<uint8_t,2*n>>(words));
    auto id=cpu.create({});
    auto run=[&] {
        cpu.reset_thread(id,{.rip=code,.rdi=data,.rsi=0x1a5,.rcx=n});
        auto start=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        auto e=cpu.run(id,n*7+1,forever);
        auto elapsed=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-start;
        check(e.reason==Reason::service && !e.state.rcx && e.state.rax==sum,"sum");
        return elapsed;
    };
    run();
    cpu.profile_frame(1);
    std::array<uint64_t,31> samples{};
    for (auto& ns : samples) ns=run();
    cpu.profile_frame(2);
    std::sort(samples.begin(),samples.end());
    std::printf("width=widen iterations=4096 median_cpu_ns=%llu p95_cpu_ns=%llu max_cpu_ns=%llu\n",
                samples[15],samples[29],samples[30]);
}
}

int main(int argc, char** argv) try {
    auto engine=fexcore();
    check(arm_native_active(*engine),"cold compiler inactive");
    if (argc==2 && std::string_view(argv[1])=="--bench") benchmark(*engine);
    else {
        registers();
        boundary();
        differential(*engine);
    }
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return std::string_view(e.what())=="unicorn_host_cache_unavailable"?77:1;
}
