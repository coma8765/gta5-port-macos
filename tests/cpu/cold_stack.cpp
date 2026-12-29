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
constexpr uint64_t code=0x180000, stack=0x200000, page=4096, sp=stack+page;
constexpr uint64_t payload=0x8877665544332211;
constexpr auto forever=std::chrono::steady_clock::time_point::max();
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

// Inspect the owner before a retry can mask a partial write or retirement.
void boundary() {
    FexMemory memory;
    auto* text=memory.map(code,page,5);
    auto* data=memory.map(stack,page,6);
    cold::Compiler compiler;
    check(compiler.active(),"missing native slab");
    std::array<uint64_t,16> regs{};
    uint8_t cancel{};
    arm_native::Bank bank{regs.data(),nullptr,nullptr,code,1,0,0x8d7,0,false};
    unsigned offset=0;
    for (bool push:{true,false}) for (bool group:{false,true})
    for (bool wide:{false,true}) for (unsigned reg=0;reg<16;++reg) {
        const auto pc=code+offset;
        if (reg>=8 || wide) text[offset++]=0x40 | (reg>>3) | (wide?8:0);
        if (group) text[offset++]=push?0xff:0x8f;
        text[offset++]=(group?(push?0xf0:0xc0):(push?0x50:0x58)) | (reg&7);
        memory.bump_text_epoch();
        for (unsigned j=0;j<16;++j) regs[j]=payload+j+1;
        regs[4]=push?sp:sp-8;
        auto expected=regs;
        expected[4]=push?sp-8:sp;
        if (!push) expected[reg]=payload;
        const auto value=push?regs[reg]:payload;
        std::memcpy(data+page-8,&payload,8);
        bank.pc=pc;
        bank.left=1;
        check(!compiler.run(memory,bank,0,0,cancel) && !bank.left && bank.pc==code+offset &&
              bank.flags==0x8d7 && regs==expected && !std::memcmp(data+page-8,&value,8),
              "register stack semantics");
    }
    constexpr uint8_t denied[]{0x50,0x58,0x66,0x50,0x66,0x58,0xff,0x30,0x8f,0x00};
    std::memcpy(text+offset,denied,sizeof(denied));
    memory.bump_text_epoch();
    auto reject=[&](unsigned index, uint64_t rsp) {
        bank.pc=code+offset+index;
        bank.left=1;
        regs[4]=rsp;
        auto before=regs;
        std::array<uint8_t,page> bytes;
        std::memcpy(bytes.data(),data,page);
        check(compiler.run(memory,bank,0,0,cancel) && bank.left==1 && bank.pc==code+offset+index &&
              regs==before && bank.flags==0x8d7 && !std::memcmp(bytes.data(),data,page),"unsafe stack entry");
    };
    for (unsigned index:{2,4,6,8}) reject(index,sp-8);
    reject(0,0);
    reject(0,sp-1);
    reject(1,sp-3);
    reject(1,sp);
    memory.protect(stack,page,4);
    reject(0,sp);
    memory.protect(stack,page,6);
    memory.fence_gpu_pages(std::array{GpuWriteRange{sp-8,8}});
    reject(0,sp);
    reject(1,sp-8);
    memory.release_gpu_pages();
    bank.pc=code+offset+1;
    check(!compiler.run(memory,bank,0,0,cancel) && !bank.left && regs[0]==payload &&
          regs[4]==sp,"pop after fence");
}

void differential(Engine& cpu) {
    auto oracle=unicorn();
    constexpr uint8_t program[]{
        0x54,0x41,0x51,0x41,0x58,0x5c,0xcc, // PUSH RSP, PUSH R9, POP R8, POP RSP
        0xff,0xf0,0x8f,0xc2,0xcc,           // FF /6 RAX, 8F /0 RDX
        0x50,0x50,0xcc,0x58,0xcc,           // second PUSH faults, or POP faults
        0x50,0x5c,0xcc                      // POP RSP overwrites the increment
    };
    for (auto* engine:{oracle.get(),&cpu}) {
        engine->map(code,page,5);
        engine->map(stack,page,6);
        engine->write(code,program);
        engine->create({.rip=code});
    }
    auto compare=[&](unsigned offset,uint64_t rsp,Reason reason,unsigned split=0) {
        auto run=[&](Engine& engine) {
            std::array<uint8_t,page> bytes{};
            engine.write(stack,bytes);
            engine.reset_thread(0,{.rip=code+offset,.rsp=rsp,.rax=payload,.r9=payload+1});
            if (split) check(engine.run(0,split,forever).reason==Reason::budget,"missing budget cut");
            auto e=engine.run(0,16,forever);
            check(e.reason==reason,"incorrect stack exit");
            engine.read(stack,bytes);
            return std::tuple{e.trap_pc,e.fault_address,std::bit_cast<std::array<uint64_t,12>>(e.state),bytes};
        };
        check(run(*oracle)==run(cpu),"stack differential");
    };
    for (unsigned cut=0;cut<=4;++cut) compare(0,sp,Reason::service,cut);
    compare(0,sp-1,Reason::service);
    compare(7,sp,Reason::service);
    compare(12,stack+8,Reason::fault);
    compare(15,sp,Reason::fault);
    compare(17,sp,Reason::service);
}

void benchmark(Engine& cpu) {
    constexpr uint8_t loop[]{
        0x41,0x51,0x57,0x56, // PUSH R9, RDI, RSI
        0x5a,0x58,0x41,0x58, // POP RDX, RAX, R8
        0x83,0xe9,1,0x75,0xf3,0xcc // SUB ECX,1, JNZ loop, INT3
    };
    constexpr unsigned n=4096;
    cpu.map(code,page,5);
    cpu.map(stack,page,6);
    cpu.write(code,loop);
    auto id=cpu.create({.rip=code});
    auto run=[&] {
        cpu.reset_thread(id,{.rip=code,.rsp=sp,.rdi=7,.rsi=9,.rcx=n,.r9=payload});
        const auto start=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        auto e=cpu.run(id,n*8+2,forever);
        const auto elapsed=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-start;
        const auto& r=e.state;
        check(e.reason==Reason::service && e.trap_pc==code+13 && !r.rcx && r.rsp==sp &&
              r.r8==payload && r.rax==7 && r.rdx==9,"timed stack loop");
        return elapsed;
    };
    run();
    cpu.profile_frame(1);
    std::array<uint64_t,31> samples{};
    for (auto& t:samples) t=run();
    cpu.profile_frame(2);
    std::sort(samples.begin(),samples.end());
    std::printf("iterations=%u samples=31 median_cpu_ns=%llu p95_cpu_ns=%llu\n",
                n,samples[15],samples[29]);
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
    std::fprintf(stderr,"cold_stack %s\n",e.what());
    return std::string_view(e.what())=="unicorn_host_cache_unavailable" ? 77 : 1;
}
