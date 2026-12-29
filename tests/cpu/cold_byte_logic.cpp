// Check the native bank directly, then compare all conditional branches
// with Unicorn across cuts on either side of a partial-register write.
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
constexpr uint64_t code=0x180000, page=4096, seed=0x81426324a536c718;
constexpr auto forever=std::chrono::steady_clock::time_point::max();
void check(bool ok,const char* msg) { if (!ok) throw std::runtime_error(msg); }

void banks() {
    FexMemory mem;
    auto* text=mem.map(code,page,5);
    cold::Compiler owner;
    check(owner.active(),"JIT backing");
    std::array<uint64_t,16> regs{}, initial{};
    for (unsigned i=0;i<16;++i) initial[i]=seed+0x103*i;
    constexpr unsigned flags=0xcd7;
    auto run=[&](const auto& expected, unsigned n, uint32_t after, uint64_t start=code) {
        uint8_t cancel{};
        arm_native::Bank bank{regs.data(),nullptr,nullptr,start,1,0,flags,0,false};
        check(owner.run(mem,bank,0,0,cancel)==!n && bank.left==!n && bank.pc==start+n &&
              bank.flags==after && regs==expected,"lane, flags or precise handoff");
    };
    for (int prefix=-1;prefix<16;++prefix) {
        const unsigned rex=prefix<0?0:0x40+prefix;
        for (unsigned op:{0x88,0x8a,0x89,0x8b}) for (unsigned fields=0;fields<64;++fields) {
            const bool half=op&1;
            if (half && (rex&8)) continue;
            unsigned n{};
            if (half) text[n++]=0x66;
            if (rex) text[n++]=rex;
            text[n++]=op;
            text[n++]=0xc0|fields;
            text[n]=0xcc;
            mem.bump_text_epoch();
            regs=initial;
            auto expected=initial;
            // Reference the little-endian byte bank independently of the emitter.
            auto offset=[&](unsigned reg) {
                return !half && !rex && reg>=4 ? 8*(reg-4)+1 : 8*reg;
            };
            auto src=offset((fields>>3)+((rex&4)?8:0));
            auto dst=offset((fields&7)+((rex&1)?8:0));
            if (op&2) std::swap(src,dst);
            std::memcpy(reinterpret_cast<uint8_t*>(expected.data())+dst,
                        reinterpret_cast<const uint8_t*>(initial.data())+src,half?2:1);
            run(expected,n,flags);
        }
        for (unsigned op:{0x24,0xa8,0x80,0xf6}) {
            const bool group=op==0x80 || op==0xf6;
            for (unsigned rm=0;rm<(group?8:1);++rm)
            for (unsigned mask:{0,1,0x55,0x7f,0x80,0xff}) {
                unsigned n{};
                if (rex) text[n++]=rex;
                text[n++]=op;
                if (group) text[n++]=(op==0x80?0xe0:0xc0)+rm;
                text[n++]=mask;
                text[n]=0xcc;
                mem.bump_text_epoch();
                const auto byte=!rex && rm>=4 ? 8*(rm-4)+1 : 8*(rm+(group && (rex&1)?8:0));
                for (unsigned value=0;value<256;++value) {
                    regs=initial;
                    reinterpret_cast<uint8_t*>(regs.data())[byte]=value;
                    auto expected=regs;
                    const auto result=value&mask;
                    if (op==0x80 || op==0x24) reinterpret_cast<uint8_t*>(expected.data())[byte]=result;
                    // CF and OF clear. Use the owner's existing cleared-AF
                    // convention for this architecturally undefined flag.
                    const auto after=(flags&~0x8d5u) | (result&128) | (result?0:64) |
                                     (std::popcount(result)%2?0:4);
                    run(expected,n,after);
                }
            }
        }
    }
    constexpr uint8_t reject[][6]{
        {0x80,0x27,1}, {0xf6,7,1}, {0x80,0xe8,1}, {0xf6,0xc8,1},
        {0xf0,0x80,0xe0,1}, {0x66,0x24,1}, {0x66,0x40,0x88,0xc0}, {0x67,0x8a,0xc4}
    };
    std::memcpy(text,reject,sizeof(reject));
    mem.bump_text_epoch();
    regs=initial;
    for (unsigned i=0;i<std::size(reject);++i) run(initial,0,flags,code+i*sizeof(reject[0]));
    for (unsigned op:{0x24,0xa8,0x88,0x8a}) {
        text[page-1]=op;
        mem.bump_text_epoch();
        run(initial,0,flags,code+page-1);
    }
    text[page-2]=0xf6;
    text[page-1]=0xc4;
    mem.bump_text_epoch();
    run(initial,0,flags,code+page-2);
}

void branches(Engine& cpu) {
    auto oracle=unicorn();
    constexpr auto base=code+page-8;
    std::array<uint8_t,32*16> image{};
    for (unsigned i=0;i<32;++i) {
        auto p=image.data()+i*16;
        const uint8_t head[]{0x88,0xc4,0x66,0x89,0xc2}; // MOV AH,AL / MOV DX,AX
        const uint8_t mask[]{0x80,0xe4,0x85};          // AND AH,0x85
        const uint8_t test[]{0x41,0xf6,0xc0,0x85};     // TEST R8B,0x85
        const uint8_t tail[]{0x40,0x8a,0xf4,uint8_t(0x70+(i&15)),1,0xcc,0xcc}; // MOV SIL,SPL / Jcc
        p=std::copy_n(head,sizeof(head),p);
        p=i<16?std::copy_n(mask,sizeof(mask),p):std::copy_n(test,sizeof(test),p);
        std::copy_n(tail,sizeof(tail),p);
    }
    for (auto* e:{oracle.get(),&cpu}) {
        e->map(code,2*page,5);
        e->write(base,image);
        e->create({});
    }
    auto run=[&](Engine& e, unsigned site, unsigned val, unsigned cut) {
        e.reset_thread(0,{.rip=base+16*site,.rsp=0x187085,.rax=(seed&~255ull)|val,
                          .rsi=seed,.rdx=seed,.r8=(seed&~255ull)|val});
        if (cut) check(e.run(0,cut,forever).reason==Reason::budget,"budget");
        auto out=e.run(0,6,forever);
        check(out.reason==Reason::service,"conditional service");
        return std::tuple{out.trap_pc,std::bit_cast<std::array<uint64_t,12>>(out.state)};
    };
    for (unsigned i=0;i<32;++i) for (unsigned value:{0,1,5,0x80,0x81,0xff})
        for (unsigned cut=0;cut<=5;++cut)
            check(run(cpu,i,value,cut)==run(*oracle,i,value,cut),"conditional differential");
    cpu.profile_frame(1);
}

void benchmark(Engine& cpu, bool scan) {
    // Optional MOVZX EAX,byte [RDI+RCX-1] splits the loop before MOV.
    constexpr uint8_t load[]{0x0f,0xb6,0x44,0x0f,0xff};
    // MOV AH,AL / AND AH,81h / MOV DX,AX / TEST AH,80h /
    // ADD EAX,1 / SUB ECX,1 / JNZ
    uint8_t body[]{0x88,0xc4,0x80,0xe4,0x81,0x66,0x89,0xc2,0xf6,0xc4,0x80,
                   0x83,0xc0,1,0x83,0xe9,1,0x75,0xed,0xcc};
    constexpr unsigned n=4096;
    cpu.map(code,page,5);
    if (scan) {
        std::array<uint8_t,n> bytes{};
        for (unsigned i=0;i<n;++i) bytes[i]=uint8_t(255-17*i);
        cpu.map(code+page,page,6);
        cpu.write(code+page,bytes);
        cpu.write(code,load);
        body[sizeof(body)-2]-=sizeof(load);
    }
    cpu.write(code+(scan?sizeof(load):0),body);
    auto id=cpu.create({});
    auto run=[&] {
        cpu.reset_thread(id,{.rip=code,.rdi=code+page,.rdx=seed,.rcx=n});
        auto start=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        auto e=cpu.run(id,n*(7+scan)+1,forever);
        auto elapsed=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-start;
        check(e.reason==Reason::service && !e.state.rcx && e.state.rax==0x8200 &&
              e.state.rdx==((seed&~0xffffull)|0x81ff),"loop result");
        return elapsed;
    };
    run();
    cpu.profile_frame(1);
    std::array<uint64_t,31> samples{};
    for (auto& t:samples) t=run();
    cpu.profile_frame(2);
    std::sort(samples.begin(),samples.end());
    std::printf("width=byte scan=%u iterations=4096 median_cpu_ns=%llu p95_cpu_ns=%llu max_cpu_ns=%llu\n",
                unsigned(scan),samples[15],samples[29],samples[30]);
}
}

int main(int argc, char** argv) try {
    auto engine=fexcore();
    check(arm_native_active(*engine),"cold compiler inactive");
    if (argc==2 && std::string_view(argv[1])=="--bench") {
        benchmark(*engine,false);
        engine.reset();
        benchmark(*fexcore(),true);
    } else {
        banks();
        branches(*engine);
    }
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return std::string_view(e.what())=="unicorn_host_cache_unavailable"?77:1;
}
