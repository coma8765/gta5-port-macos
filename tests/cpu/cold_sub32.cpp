// Verify SUB r32,m32 before a checked retry and against an independent engine.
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
constexpr uint64_t code=0x180000, data=0x200000, page=4096, end=data+4*page;
constexpr auto forever=std::chrono::steady_clock::time_point::max();
void check(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }

void boundary() {
    cold::Compiler owner;
    check(owner.active(),"missing cold owner");
    FexMemory mem;
    auto* text=mem.map(code,page,5);
    auto* bytes=mem.map(data,page*2,4);
    constexpr uint8_t image[][8]{
        {0x2b,7},                    // EAX -= [RDI]
        {0x2b,0x3f},                 // EDI -= [RDI]
        {0x47,0x2b,0x5c,0x81,0xf0}, // R11D -= [R9+R8*4-16]
        {0x2b,0x15},                 // EDX -= [RIP+disp32]
        {0x2b,0x0c,0x8f},            // ECX -= [RDI+RCX*4]
        {0x29,7}, {0x66,0x2b,7}, {0x48,0x2b,7}, {0xf0,0x2b,7}, {0x67,0x2b,7}
    };
    std::memcpy(text,image,sizeof(image));
    constexpr int32_t disp=data-(code+24+6);
    std::memcpy(text+26,&disp,4);
    text[page-2]=0x2b;
    text[page-1]=4; // Missing SIB.
    constexpr uint32_t one=1;
    std::memcpy(bytes,&one,4);
    std::memcpy(bytes+4,&one,4);
    std::memcpy(bytes+page-3,&one,4);
    auto run=[&](unsigned offset, unsigned length=0, unsigned dst=0, uint64_t src=data,
                 uint8_t cancel=0) {
        std::array<uint64_t,16> regs{};
        regs.fill(0xfeedface80000000);
        regs[1]=1;
        regs[7]=regs[9]=src;
        regs[8]=4;
        auto expected=regs;
        // Arithmetic flags for 0x80000000 - 1 or one of the address aliases.
        unsigned flags=0x816;
        if (dst==7) flags=src==data?0x16:0x06; // 0x1fffff or 0x200ffc
        if (dst==1) flags=0x46; // 1 - 1
        if (length) expected[dst]=uint32_t(regs[dst]-1);
        arm_native::Bank bank{regs.data(),nullptr,nullptr,code+offset,1,0,0xad7,0,false};
        const bool bridge=owner.run(mem,bank,0,0,cancel);
        check(bridge==(!length && !cancel) && bank.pc==code+offset+length && bank.left==!length &&
              bank.flags==(length?(flags|0x200):0xad7) && regs==expected,"SUB native boundary");
    };
    run(0,2);
    run(8,2,7);
    run(16,5,11);
    run(24,6,2);
    run(32,3,1);
    for (unsigned i=5;i<std::size(image);++i) run(i*8);
    run(page-2);
    run(0,0,0,data,1);
    run(0,0,0,data+2*page-3);
    run(0,0,0,UINT64_MAX-2);
    const auto cross=data+page-3;
    run(8,2,7,cross);
    run(16,5,11,cross);
    mem.fence_gpu_pages(std::array{GpuWriteRange{data+page,1}});
    run(16,0,11,cross);
    mem.release_gpu_pages();
    run(16,5,11,cross);
    mem.protect(data+page,page,FexMemory::gpu_only);
    run(16,0,11,cross);
}

auto state(const Exit& e) {
    return std::tuple{e.reason,e.trap_pc,e.fault_address,std::bit_cast<std::array<uint64_t,12>>(e.state)};
}

void differential(Engine& cpu) {
    // Materialize the actual flags into RDX, including OF and AF.
    constexpr uint8_t body[]{
        0x2b,7,0x9c,0x5a,0xcc,              // SUB EAX,[RDI], PUSHFQ, POP RDX, INT3
        0x2b,0x44,0x8f,0xfc,0x9c,0x5a,0xcc // SUB EAX,[RDI+RCX*4-4], same capture
    };
    auto oracle=unicorn();
    for (auto* engine:{oracle.get(),&cpu}) {
        engine->map(code,page,5);
        engine->map(data,4*page,6);
        engine->map(end+page,page,6);
        engine->write(code,body);
        engine->create({});
    }
    using Word=std::array<uint8_t,4>;
    constexpr uint32_t pairs[][2]{{0,1},{0x80000000,1},{0x7fffffff,0xffffffff},{16,1},{1,1},{2,1}};
    for (unsigned offset:{0,5}) for (auto [lhs,rhs]:pairs)
    for (auto src:{data,data+1,data+page-3,data+page-2,data+page-1,end-4})
    for (unsigned split:{0,1}) {
        auto run=[&](Engine& engine) {
            engine.write(src,std::bit_cast<Word>(rhs));
            engine.reset_thread(0,{.rip=code+offset,.rsp=end+2*page,.rax=0xcafebabe00000000|lhs,.rdi=src,.rcx=1});
            if (split) check(engine.run(0,1,forever).reason==Reason::budget,"SUB budget");
            auto e=engine.run(0,16,forever);
            Word bytes;
            engine.read(src,bytes);
            check(e.reason==Reason::service && e.state.rax==lhs-rhs &&
                  bytes==std::bit_cast<Word>(rhs),"SUB result");
            return state(e);
        };
        check(run(*oracle)==run(cpu),"SUB register or flags differential");
    }
    for (auto src:{end-3,end-2,end-1,end}) {
        auto run=[&](Engine& engine) {
            engine.reset_thread(0,{.rip=code+5,.rax=UINT64_MAX,.rdi=src,.rcx=1});
            auto e=engine.run(0,16,forever);
            check(e.reason==Reason::fault && e.state.rip==code+5 && e.state.rax==UINT64_MAX,
                  "fault changed SUB destination");
            return state(e);
        };
        check(run(*oracle)==run(cpu),"SUB fault differential");
    }
}

// Reverse scan with both addressing forms. Every input affects EAX.
void benchmark(Engine& cpu) {
    constexpr uint8_t loop[]{
        0x2b,0x44,0x8f,0xfc, // SUB EAX,[RDI+RCX*4-4]
        0x2b,0x06,           // SUB EAX,[RSI]
        0x83,0xe9,1,0x75,0xf5,0xcc // SUB ECX,1, JNZ loop, INT3
    };
    std::array<uint32_t,4096> words{};
    uint32_t expected{};
    for (unsigned i=0;i<words.size();++i) {
        words[i]=17+11*i;
        expected-=words[i]+words[0];
    }
    cpu.map(code,page,5);
    cpu.map(data,sizeof(words),6);
    cpu.write(code,loop);
    cpu.write(data,std::bit_cast<std::array<uint8_t,sizeof(words)>>(words));
    auto id=cpu.create({});
    auto run=[&] {
        cpu.reset_thread(id,{.rip=code,.rdi=data,.rsi=data,.rcx=words.size()});
        const auto start=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        auto e=cpu.run(id,4*words.size()+2,forever);
        const auto elapsed=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-start;
        check(e.reason==Reason::service && e.trap_pc==code+11 && !e.state.rcx &&
              e.state.rax==expected,"timed memory SUB loop");
        return elapsed;
    };
    run();
    cpu.profile_frame(1);
    std::array<uint64_t,31> samples{};
    for (auto& t:samples) t=run();
    cpu.profile_frame(2);
    std::sort(samples.begin(),samples.end());
    std::printf("iterations=4096 samples=31 median_cpu_ns=%llu p95_cpu_ns=%llu\n",
                samples[15],samples[29]);
}
}

int main(int argc,char** argv) try {
    auto trial=fexcore();
    check(arm_native_active(*trial),"cold compiler inactive");
    if (argc==2 && std::string_view(argv[1])=="--benchmark") benchmark(*trial);
    else {
        boundary();
        differential(*trial);
    }
} catch (const std::exception& e) {
    std::fprintf(stderr,"cold_sub32 %s\n",e.what());
    return std::string_view(e.what())=="unicorn_host_cache_unavailable" ? 77 : 1;
}
