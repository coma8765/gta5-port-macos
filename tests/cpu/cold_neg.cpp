// NEG and immediate arithmetic against the register bank and Unicorn.
#include "cpu/cold_compiler.hpp"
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
constexpr uint64_t code=0x180000, page=4096, data=code+16384;
constexpr auto forever=std::chrono::steady_clock::time_point::max();
void check(bool ok,const char* why) { if (!ok) throw std::runtime_error(why); }

constexpr uint64_t values[]{0,1,15,16,0x7fffffff,0x80000000,0xffffffff,
    INT64_MAX,1ull<<63,~0ull,0xabadcafe00000000,0xabcd1234567890ef};

void aliases() {
    cold::Compiler owner;
    FexMemory memory;
    auto* text=memory.map(code,page,5);
    uint8_t cancel{};
    constexpr unsigned forms=17*8; // No prefix and each REX, all eight fields.
    for (unsigned i=0;i<forms;++i) {
        auto* p=text+16*i;
        if (i>=8) *p++=0x40+(i/8-1);
        *p++=0xf7;
        *p++=0xd8+(i&7);
        *p=0xcc;
    }
    for (unsigned i=0;i<forms;++i) {
        const unsigned rex=i<8?0:0x40+(i/8-1);
        const auto dst=(i&7)+8*(rex&1);
        const auto mask=rex&8?UINT64_MAX:uint64_t(UINT32_MAX);
        const auto pc=code+16*i;
        for (auto value:values) {
            std::array<uint64_t,16> regs;
            regs.fill(0xabcdef0123456789);
            regs[dst]=value;
            auto expected=regs;
            const auto x=value&mask, result=(-x)&mask, sign=1+(mask>>1);
            expected[dst]=result;
            const unsigned flags=(x!=0) | (x==sign?0x800:0) | (x&15?16:0) |
                (result&sign?128:0) | (result?0:64) | (std::popcount(uint8_t(result))%2?0:4);
            arm_native::Bank bank{regs.data(),nullptr,nullptr,pc,1,0,0xad7,0,false};
            check(!owner.run(memory,bank,0,0,cancel) && bank.pc==pc+2+!!rex && !bank.left &&
                  bank.flags==(flags|0x202) && regs==expected,"NEG flags, width or alias");
        }
    }
}

// The immediate in every accumulator form is four bytes even with REX.W.
// Vary B and R to catch accidental register selection or opcode extension.
struct Form { uint8_t bytes[7]; unsigned n; };
constexpr Form forms[]{
    {{0xf7,0xd8},2}, {{0x4d,0xf7,0xd9},3},
    {{0x41,0x05,1,0,0,0},6}, {{0x48,0x05,0xff,0xff,0xff,0xff},6},
    {{0x0d,0,0,1,0},5}, {{0x49,0x0d,0,0,0,0x80},6},
    {{0x25,0xff,0,0,0x80},5}, {{0x4f,0x25,0,0,0xff,0x80},6},
    {{0x2d,1,0,0,0},5}, {{0x48,0x2d,0xff,0xff,0xff,0x7f},6},
    {{0x35,0xff,0xff,0,0},5}, {{0x48,0x35,0,0,0,0x80},6},
    {{0x3d,0xff,0xff,0xff,0x7f},5}, {{0x49,0x3d,0,0,0,0x80},6},
    {{0xa9,1,0,0,0},5}, {{0x48,0xa9,0,0,1,0xff},6},
    {{0xf7,0xc2,0,0xff,0,0x80},6}, {{0x49,0xf7,0xc0,0,0,0,0x80},7},
    {{0x49,0x81,0xe0,0,0,1,0xff},7}, {{0x48,0x83,0xe2,0x80},4},
};

void differential(Engine& cpu) {
    cold::Compiler owner;
    FexMemory memory;
    auto* text=memory.map(code,page,5);
    constexpr uint8_t tail[]{0x71,5,0xbe,1,0,0,0,0x9c,0x59,0xcc}; // JNO, MOV ESI,1, PUSHFQ, POP RCX
    for (unsigned i=0;i<std::size(forms);++i) {
        auto* p=std::copy_n(forms[i].bytes,forms[i].n,text+32*i);
        std::copy_n(tail,sizeof(tail),p);
    }
    constexpr uint8_t refused[][8]{
        {0x66,0xf7,0xd8},{0x66,0x25,1,2},{0xf0,0xf7,0xd9},{0x67,0xf7,0xd8},
        {0xf7,0x1f},{0x48,0xf7,7,1},{0xf7,0xc8},{0x48,0xf7,0xd0},
        // SBB EAX,imm8 is covered by cold_links. The 16-bit form still declines.
        {0x15,1},{0x48,0x1d,1},{0x81,0xd0,1},{0x66,0x83,0xd8,1}
    };
    std::memcpy(text+1024,refused,sizeof(refused));
    std::memcpy(text+page-5,forms[7].bytes,5); // Truncated AND RAX,imm32.
    uint8_t cancel{};
    for (unsigned i=0;i<=std::size(refused);++i) {
        std::array<uint64_t,16> regs{};
        regs.fill(0x123456789abcdef0);
        const auto before=regs;
        const auto pc=i==std::size(refused)?code+page-5:code+1024+8*i;
        arm_native::Bank bank{regs.data(),nullptr,nullptr,pc,1,0,0xad7,0,false};
        check(owner.run(memory,bank,0,0,cancel) && bank.pc==pc && bank.left==1 &&
              bank.flags==0xad7 && regs==before,"refusal changed state");
    }
    auto oracle=unicorn();
    for (auto* engine:{oracle.get(),&cpu}) {
        engine->map(code,page,5);
        engine->map(data,page,6);
        engine->write(code,{text,page});
        engine->create({});
    }
    for (unsigned i=0;i<std::size(forms);++i) for (auto x:values) {
        const auto pc=code+32*i;
        std::array<uint64_t,16> regs{x,0,x,0,data+page,0,0,0,x,x};
        arm_native::Bank bank{regs.data(),nullptr,nullptr,pc,1,0,0xad7,0,false};
        check(!owner.run(memory,bank,0,0,cancel) && bank.pc==pc+forms[i].n && !bank.left,
              "missing native form");
        auto run=[&](Engine& engine,bool split) {
            engine.reset_thread(0,{.rip=pc,.rsp=data+page,.rax=x,.rdx=x,.r8=x,.r9=x});
            if (split) {
                auto e=engine.run(0,1,forever);
                check(e.reason==Reason::budget && e.state.rip==bank.pc,"immediate budget");
            }
            const auto e=engine.run(0,16,forever);
            const auto& r=e.state;
            check(e.reason==Reason::service && e.trap_pc==bank.pc+sizeof(tail)-1 &&
                  r.rax==regs[0] && r.rdx==regs[2] && r.r8==regs[8] && r.r9==regs[9] &&
                  (r.rcx&0x8d5)==(bank.flags&0x8d5) && r.rsi==bool(bank.flags&0x800),
                  "observed result, branch or flags");
            return std::bit_cast<std::array<uint64_t,12>>(r);
        };
        const auto ref=run(*oracle,false);
        check(ref==run(cpu,false) && ref==run(cpu,true),"immediate differential");
    }
}

void benchmark(Engine& cpu) {
    constexpr uint8_t loop[]{
        0x8b,0x44,0x8f,0xfc,        // MOV EAX,[RDI+4*RCX-4]
        0xf7,0xd8,                  // NEG EAX
        0x25,0xff,0,0,0xff,         // AND EAX,0xff0000ff
        0x48,0x01,0xc2,             // ADD RDX,RAX
        0x83,0xe9,1,0x75,0xed,0xcc  // SUB ECX,1, JNZ, INT3
    };
    std::array<uint32_t,4096> input;
    uint64_t expected{};
    for (unsigned i=0;i<input.size();++i) {
        input[i]=0x9e3779b9u*i;
        expected+=(-input[i])&0xff0000ffu;
    }
    cpu.map(code,page,5);
    cpu.write(code,loop);
    cpu.map(data,sizeof(input),6);
    cpu.write(data,{reinterpret_cast<const uint8_t*>(input.data()),sizeof(input)});
    const auto id=cpu.create({});
    auto run=[&] {
        cpu.reset_thread(id,{.rip=code,.rdi=data,.rcx=input.size()});
        auto start=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        auto e=cpu.run(id,6*input.size()+1,forever);
        auto elapsed=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-start;
        check(e.reason==Reason::service && e.trap_pc==code+sizeof(loop)-1 &&
              !e.state.rcx && !e.state.rax && e.state.rdx==expected,"timed NEG/AND loop");
        return elapsed;
    };
    run();
    cpu.profile_frame(1);
    std::array<uint64_t,31> samples{};
    for (auto& t:samples) t=run();
    cpu.profile_frame(2);
    std::sort(samples.begin(),samples.end());
    std::printf("width=32 iterations=4096 samples=31 median_cpu_ns=%llu p95_cpu_ns=%llu\n",
                samples[15],samples[29]);
}
}

int main(int argc,char** argv) try {
    auto trial=fexcore();
    check(arm_native_active(*trial),"cold compiler inactive");
    if (argc==2 && std::string_view(argv[1])=="--bench") benchmark(*trial);
    else { aliases(); differential(*trial); }
} catch (const std::exception& e) {
    std::fprintf(stderr,"cold_neg %s\n",e.what());
    return std::string_view(e.what())=="unicorn_host_cache_unavailable"?77:1;
}
