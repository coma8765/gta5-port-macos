// Signed register products, including the pinned undefined flag values.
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
constexpr uint64_t code=0x180000, page=4096, stack=code+2*page;
constexpr auto forever=std::chrono::steady_clock::time_point::max();
void check(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }

struct Form {
    uint8_t bytes[7];
    unsigned length,dst,src;
    int64_t immediate{};
};
constexpr Form forms[]{
    {{0x48,0xf7,0xe8},3,0,0}, // RDX:RAX = RAX * RAX
    {{0x48,0xf7,0xea},3,0,2}, // RDX aliases the source
    {{0x49,0xf7,0xe8},3,0,8},
    {{0x48,0x0f,0xaf,0xc2},4,0,2},
    {{0x4d,0x0f,0xaf,0xc8},4,9,8},
    {{0x48,0x0f,0xaf,0xd2},4,2,2},
    {{0x48,0x69,0xc2,0xff,0xff,0xff,0x7f},7,0,2,INT32_MAX},
    {{0x4d,0x69,0xc0,0,0,0,0x80},7,8,8,INT32_MIN},
    {{0x4c,0x69,0xc8,0xff,0xff,0xfe,0xff},7,9,0,-65537},
    {{0x48,0x6b,0xc0,0x80},4,0,0,-128},
    {{0x4d,0x6b,0xc8,0xff},4,9,8,-1},
    {{0x48,0x6b,0xd0,0x7f},4,2,0,127},
    {{0x48,0x6b,0xc2,0},4,0,2,0},
    {{0xf7,0xe8},2,0,0}, // EDX:EAX = EAX * EAX
    {{0xf7,0xea},2,0,2},
    {{0x41,0xf7,0xe9},3,0,9},
    {{0x0f,0xaf,0xc2},3,0,2},
    {{0x45,0x0f,0xaf,0xc8},4,9,8},
    {{0x69,0xc2,0,0,0,0x80},6,0,2,INT32_MIN},
    {{0x45,0x69,0xc8,0xff,0xff,0xff,0x7f},7,9,8,INT32_MAX},
    {{0x6b,0xc2,0x80},3,0,2,-128},
    {{0x45,0x6b,0xc8,0xff},4,9,8,-1},
};

void differential(Engine& cpu) {
    cold::Compiler owner;
    FexMemory memory;
    auto* text=memory.map(code,page,5);
    constexpr uint8_t prefix[]{0x83,0xf9,1}; // CMP ECX,1 sets AF and CF
    constexpr uint8_t tail[]{0x71,5,0xbe,1,0,0,0,0x9c,0x59,0xcc}; // JNO, MOV ESI,1, PUSHFQ, POP RCX
    for (unsigned i=0;i<std::size(forms);++i) {
        auto* p=std::copy_n(prefix,sizeof(prefix),text+32*i);
        p=std::copy_n(forms[i].bytes,forms[i].length,p);
        std::copy_n(tail,sizeof(tail),p);
    }
    constexpr uint8_t refused[][8]{
        {0x48,0xf7,0xe2}, {0x48,0xf7,0xfa}, {0x48,0xf7,0x2f}, // MUL, IDIV, memory
        {0x48,0x0f,0xaf,7}, {0x48,0x69,7,1}, {0x48,0x6b,7,1},
        {0xf0,0x48,0x0f,0xaf,0xc2}, {0x66,0x0f,0xaf,0xc2},
        {0xf7,0xe2}, {0xf7,0xfa}, {0xf7,0x2f}, {0x0f,0xaf,7}, {0x69,7,1}, {0x6b,7,1},
        {0xf0,0x0f,0xaf,0xc2}, {0x66,0x6b,0xc2,1}, {0x66,0xf7,0xea}
    };
    std::memcpy(text+1024,refused,sizeof(refused));
    constexpr uint8_t truncated[]{0x48,0x69,0xc2,1,2,3}; // Missing final byte with or without REX.W.
    std::memcpy(text+page-sizeof(truncated),truncated,sizeof(truncated));
    uint8_t cancel{};
    auto refuse=[&](uint64_t pc) {
        std::array<uint64_t,16> regs{};
        regs.fill(0x123456789abcdef0);
        const auto before=regs;
        arm_native::Bank bank{regs.data(),nullptr,nullptr,pc,1,0,0xad7,0,false};
        check(owner.run(memory,bank,0,0,cancel) && bank.pc==pc && bank.left==1 &&
              bank.flags==0xad7 && regs==before,"unsupported form mutated state");
    };
    for (unsigned i=0;i<std::size(refused);++i) refuse(code+1024+sizeof(refused[0])*i);
    refuse(code+page-sizeof(truncated));
    refuse(code+page-sizeof(truncated)+1);

    auto oracle=unicorn();
    for (auto* engine:{oracle.get(),&cpu}) {
        engine->map(code,page,5);
        engine->map(stack-page,page,6);
        engine->write(code,{text,page});
        engine->create({});
    }
    for (unsigned i=0;i<std::size(forms);++i) {
        const auto& f=forms[i];
        const bool rex=(f.bytes[0]&0xf0)==0x40;
        const auto op=f.bytes[rex];
        const bool wide=rex && (f.bytes[0]&8);
        const unsigned bits=wide?64:32;
        const uint64_t sign=1ull<<(bits-1), mask=sign|(sign-1);
        const uint64_t values[]{0,1,2,3,sign-1,sign,sign+1,~0ull,0xcafe123456789abfull};
        for (auto lhs:values) for (auto rhs:values) {
            const auto pc=code+32*i;
            const auto r9=f.src==9?rhs:lhs;
            std::array<uint64_t,16> regs{lhs,0,rhs,0,stack,0,0,0,rhs,r9};
            auto expected=regs;
            auto input=[&](unsigned r) { return wide?int64_t(regs[r]):int32_t(regs[r]); };
            const __int128 product=__int128(input(f.src))*((op==0x69 || op==0x6b)?f.immediate:input(f.dst));
            const uint64_t low=uint64_t(product)&mask;
            const bool overflow=product>=sign || product<-__int128(sign);
            expected[f.dst]=low;
            if (op==0xf7) expected[2]=uint64_t(product>>bits)&mask;
            const unsigned flags=(overflow?0x801:0) | (low&sign?0x80:0) |
                (!low?0x40:0) | (std::popcount(uint8_t(low))%2?0:4);
            arm_native::Bank bank{regs.data(),nullptr,nullptr,pc+3,1,0,0xad7,0,false};
            check(!owner.run(memory,bank,0,0,cancel) && bank.pc==pc+3+f.length && !bank.left &&
                  regs==expected && bank.flags==(0x202|flags),"direct product or flags");

            auto run=[&](Engine& engine,bool split) {
                engine.reset_thread(0,{.rip=pc,.rsp=stack,.rax=lhs,.rdx=rhs,.r8=rhs,.r9=r9});
                if (split) {
                    auto e=engine.run(0,2,forever);
                    check(e.reason==Reason::budget && e.state.rip==bank.pc,"IMUL budget");
                }
                const auto e=engine.run(0,16,forever);
                const auto& r=e.state;
                check(e.reason==Reason::service && e.trap_pc==bank.pc+sizeof(tail)-1 &&
                      r.rax==expected[0] && r.rdx==expected[2] && r.r8==expected[8] && r.r9==expected[9] &&
                      (r.rcx&0x8d5)==flags && r.rsi==overflow,"observed product, branch or flags");
                return std::bit_cast<std::array<uint64_t,12>>(r);
            };
            const auto ref=run(*oracle,false);
            check(ref==run(cpu,false) && ref==run(cpu,true),"IMUL differential");
        }
    }
}

void benchmark(Engine& cpu) {
    constexpr uint8_t loop[]{
        0x48,0x0f,0xaf,0xc2, // IMUL RAX,RDX
        0x48,0x6b,0xc0,0xfd, // IMUL RAX,RAX,-3
        0x83,0xe9,1,0x75,0xf3,0xcc // SUB ECX,1, JNZ loop, INT3
    };
    constexpr unsigned n=4096;
    uint64_t expected=7;
    for (unsigned i=0;i<n;++i) expected*=uint64_t(-15);
    cpu.map(code,page,5);
    cpu.write(code,loop);
    const auto id=cpu.create({});
    auto run=[&] {
        cpu.reset_thread(id,{.rip=code,.rax=7,.rdx=5,.rcx=n});
        const auto start=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        auto e=cpu.run(id,4*n+1,forever);
        const auto elapsed=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-start;
        check(e.reason==Reason::service && e.trap_pc==code+13 && !e.state.rcx &&
              e.state.rax==expected,"timed IMUL loop");
        return elapsed;
    };
    run();
    cpu.profile_frame(1);
    std::array<uint64_t,31> samples{};
    for (auto& t:samples) t=run();
    cpu.profile_frame(2);
    std::sort(samples.begin(),samples.end());
    std::printf("iterations=%u samples=31 median_cpu_ns=%llu p95_cpu_ns=%llu\n",n,samples[15],samples[29]);
}
}

int main(int argc,char** argv) try {
    auto trial=fexcore();
    check(arm_native_active(*trial),"cold compiler inactive");
    if (argc==2 && std::string_view(argv[1])=="--benchmark") benchmark(*trial);
    else differential(*trial);
} catch (const std::exception& e) {
    std::fprintf(stderr,"cold_imul %s\n",e.what());
    return std::string_view(e.what())=="unicorn_host_cache_unavailable"?77:1;
}
