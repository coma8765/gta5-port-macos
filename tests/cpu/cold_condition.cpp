// Exhaust the full condition and register matrix in the native owner.
// The separate persistent FEX and Unicorn fixtures observe RFLAGS after INT3.
#include "cpu/cold_compiler.hpp"
#include "cpu/fex_memory.hpp"
#include "cpu/guest_integer.hpp"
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

void direct() {
    cold::Compiler owner;
    FexMemory mem;
    constexpr auto bytes=4*page;
    auto* text=mem.map(code,bytes,5);
    constexpr uint8_t refused[][8]{
        {0x0f,0x44,7}, {0x66,0x0f,0x45,7}, {0x4c,0x0f,0x4f,4,7}, {0x0f,0x94,7},
        {0x66,0x0f,0x94,0xc0}, {0x67,0x0f,0x44,0xc0}, {0xf0,0x0f,0x94,0xc0},
        {0x40,0x40,0x0f,0x94,0xc0}, {0x66,0x48,0x0f,0x44,0xc0}
    };
    std::memcpy(text,refused,sizeof(refused));
    text[bytes-2]=0x0f;
    text[bytes-1]=0x45;
    uint8_t cancel{};
    for (unsigned i=0;i<=std::size(refused);++i) {
        std::array<uint64_t,16> regs{};
        regs.fill(0x123456789abcdef0);
        const auto before=regs;
        const auto pc=i==std::size(refused)?code+bytes-2:code+8*i;
        arm_native::Bank bank{regs.data(),nullptr,nullptr,pc,1,0,0xad7,0,false};
        check(owner.run(mem,bank,0,0,cancel) && regs==before && bank.pc==pc &&
              bank.flags==0xad7 && bank.left==1,"declined condition changed state");
    }
    // Each slot is independent. Start two bytes before a page boundary
    // modulo the stride to exercise straddling instruction fetches.
    unsigned offset=126;
    for (unsigned cc=0;cc<16;++cc) for (unsigned bits:{8,16,32,64}) {
        for (unsigned form=0;form<(bits==8?20:32);++form) {
            const bool high=bits==8 && form>=4 && form<8;
            const unsigned dst=bits==8?(form<4?form:form-4):form%16;
            const unsigned src=form<16?(dst+9)%16:dst;
            auto* p=text+offset;
            if (bits==8) {
                if (form>=8) *p++=form<12?0x40:0x4f;
                *p++=0x0f;
                *p++=0x90+cc;
                *p++=0xc0 | ((cc&7)<<3) | (high?form:dst&7);
            } else {
                if (bits==16) *p++=0x66;
                const auto rex=0x40 | (bits==64?8:0) | (dst>>3<<2) | (src>>3);
                if (rex!=0x40) *p++=rex;
                *p++=0x0f;
                *p++=0x40+cc;
                *p++=0xc0 | ((dst&7)<<3) | (src&7);
            }
            *p=0xcc;
            for (unsigned f=0;f<32;++f) {
                const unsigned flags=0x212 | (f&1) | ((f&2)<<1) | ((f&12)<<4) | ((f&16)<<7);
                const bool taken=integer::cond(flags,cc);
                std::array<uint64_t,16> regs;
                for (unsigned i=0;i<16;++i) regs[i]=0xabcdeff012341234ull+0x0101010101010101ull*i;
                auto expected=regs;
                auto& r=expected[dst];
                if (bits==8) {
                    const unsigned shift=high?8:0;
                    r=(r&~(0xffull<<shift)) | (uint64_t(taken)<<shift);
                } else if (bits==16) {
                    if (taken) r=(r&~0xffffull) | uint16_t(regs[src]);
                } else {
                    if (taken) r=regs[src];
                    if (bits==32) r=uint32_t(r);
                }
                arm_native::Bank bank{regs.data(),nullptr,nullptr,code+offset,1,0,flags,0,false};
                check(!owner.run(mem,bank,0,0,cancel) && bank.pc==code+(p-text) && !bank.left &&
                      bank.flags==flags && regs==expected,"condition result or flags");
            }
            offset+=8;
        }
    }
    check(offset<bytes-2,"fixture capacity");
}

void boundaries() {
    cold::Compiler owner;
    FexMemory mem;
    auto* text=mem.map(code,page,5);
    auto* data=mem.map(code+page,page,4);
    data[0]=47;
    // A RAM suffix must never consume its host pointer as a predicate.
    constexpr uint8_t load[]{0x8b,7,0x0f,0x44,0xc2,0xcc};
    // SETNE AL, SUB ECX,1, JNZ. First lap sees ZF=1, others see ZF=0.
    constexpr uint8_t loop[]{0x0f,0x95,0xc0,0x83,0xe9,1,0x75,0xf8,0xcc};
    std::memcpy(text,load,sizeof(load));
    std::memcpy(text+32,loop,sizeof(loop));
    uint8_t cancel{};
    std::array<uint64_t,16> regs{0,257,7,0,0,0,0,code+page};
    arm_native::Bank bank{regs.data(),nullptr,nullptr,code,2,0,2,0,false};
    check(!owner.run(mem,bank,0,0,cancel) && !bank.left && bank.pc==code+5 && regs[0]==47,
          "RAM operand alias");
    bank.pc=code+32;
    bank.left=3*257;
    bank.flags=0x42;
    check(!owner.run(mem,bank,0,0,cancel) && !bank.left && bank.pc==code+40 &&
          regs[0]==1 && !regs[1] && !owner.promotions().queued,"stale loop condition");
}

void differential(Engine& cpu) {
    // CMP RDI,RSI / CMOVcc R8W,R9W / SETcc AH / Jcc / INT3 / INT3.
    std::array<uint8_t,page> text{};
    for (unsigned cc=0;cc<16;++cc) {
        const uint8_t body[]{0x48,0x39,0xf7,0x66,0x45,0x0f,uint8_t(0x40+cc),0xc1,
                             0x0f,uint8_t(0x90+cc),0xc4,uint8_t(0x70+cc),1,0xcc,0xcc};
        std::memcpy(text.data()+cc*16,body,sizeof(body));
    }
    auto oracle=unicorn();
    for (auto* engine:{oracle.get(),&cpu}) {
        engine->map(code,page,5);
        engine->write(code,text);
        engine->create({});
    }
    for (unsigned cc=0;cc<16;++cc) for (uint64_t x:{0ull,1ull,2ull,1ull<<63}) {
        auto run=[&](Engine& engine,unsigned cut) {
            const auto pc=code+cc*16;
            engine.reset_thread(0,{.rip=pc,.rax=0xdeadbeefd15ea5ed,.rdi=x,.rsi=1,
                                   .r8=0x1122334455667788,.r9=0x8899aabbccddeeff});
            if (cut) {
                constexpr unsigned offsets[]{0,3,8,11};
                const auto mid=engine.run(0,cut,forever);
                check(mid.reason==Reason::budget && mid.state.rip==pc+offsets[cut],"budget cut");
            }
            const auto e=engine.run(0,16,forever);
            check(e.reason==Reason::service && e.trap_pc==pc+13+uint8_t(e.state.rax>>8),
                  "SET result or Jcc");
            return std::bit_cast<std::array<uint64_t,12>>(e.state);
        };
        const auto expected=run(*oracle,0);
        for (unsigned cut=0;cut<=3;++cut) check(expected==run(cpu,cut),"16-bit differential");
    }
}

void benchmark(Engine& cpu) {
    constexpr uint8_t loop[]{
        0xf6,0xc1,1,              // TEST CL,1
        0x0f,0x45,0xc2,           // CMOVNE EAX,EDX
        0x41,0x0f,0x95,0xc0,      // SETNE R8B
        0x0f,0x44,0xc6,           // CMOVE EAX,ESI
        0x41,0x01,0xc1,           // ADD R9D,EAX
        0x83,0xe9,1,0x75,0xeb,0xcc
    };
    constexpr unsigned n=4096;
    cpu.map(code,page,5);
    cpu.write(code,loop);
    auto id=cpu.create({});
    auto run=[&] {
        cpu.reset_thread(id,{.rip=code,.rax=~0ull,.rsi=7,.rdx=3,.rcx=n,.r8=0xfedcba98});
        auto start=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        auto e=cpu.run(id,7*n+1,forever);
        auto elapsed=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-start;
        check(e.reason==Reason::service && e.trap_pc==code+sizeof(loop)-1 &&
              !e.state.rcx && e.state.rax==3 && e.state.r8==0xfedcba01 && e.state.r9==5*n,"timed state");
        return elapsed;
    };
    run();
    cpu.profile_frame(1);
    std::array<uint64_t,31> times{};
    for (auto& t:times) t=run();
    cpu.profile_frame(2);
    std::sort(times.begin(),times.end());
    std::printf("iterations=%u samples=31 median_cpu_ns=%llu p95_cpu_ns=%llu\n",n,times[15],times[29]);
}
}

int main(int argc,char** argv) try {
    auto cpu=fexcore();
    check(arm_native_active(*cpu),"cold compiler inactive");
    if (argc==2 && std::string_view(argv[1])=="--bench") benchmark(*cpu);
    else { direct(); boundaries(); differential(*cpu); }
} catch (const std::exception& e) {
    std::fprintf(stderr,"cold_condition %s\n",e.what());
    return std::string_view(e.what())=="unicorn_host_cache_unavailable"?77:1;
}
