// MOVZX from ordinary byte memory. Check the native boundary before a
// fallback can conceal a failed grant or a partial register write.
#include "cpu/cold_compiler.hpp"
#include "cpu/fex_memory.hpp"
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string_view>
#include <tuple>

using namespace ps5::cpu;
namespace {
constexpr uint64_t code=0x190000, page=4096, data=0x100040000, end=data+page;
constexpr auto forever=std::chrono::steady_clock::time_point::max();
void check(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }

void boundary() {
    cold::Compiler owner;
    check(owner.active(),"native emitter unavailable");
    FexMemory mem;
    auto* text=mem.map(code,page,5);
    auto* ram=mem.map(data,page,6);
    // R9 <- byte [R8+R12*4-2]. The instruction straddles executable pages.
    constexpr uint8_t load[]{0x4f,0x0f,0xb6,0x4c,0xa0,0xfe};
    constexpr uint64_t site=code+page-4;
    std::memcpy(text+page-4,load,4);
    constexpr uint8_t unsupported[][8]{
        {0x67,0x0f,0xb6,7}, {0x66,0x48,0x0f,0xb6,0x04,0x0f}, {0x64,0x0f,0xb6,0x04,0x0f}
    };
    std::memcpy(text,unsupported,sizeof(unsupported));
    // R9 <- byte [RIP+disp32]. RIP is measured from the next instruction.
    constexpr uint64_t near=code+3*page;
    mem.map(near,page,4)[0]=0x81;
    constexpr uint8_t relative[]{0x4c,0x0f,0xb6,0x0d};
    constexpr int32_t displacement=near-code-128-8;
    std::memcpy(text+128,relative,4);
    std::memcpy(text+132,&displacement,4);
    auto run=[&](uint64_t pc, int expected, unsigned size=sizeof(load)) {
        std::array<uint64_t,16> regs{};
        regs[7]=data;
        regs[8]=end-3;
        regs[9]=UINT64_MAX;
        regs[12]=1;
        auto after=regs;
        if (expected>=0) after[9]=expected;
        uint8_t cancel{};
        arm_native::Bank bank{regs.data(),nullptr,nullptr,pc,1,0,0x8d7,0,false};
        const bool bridge=owner.run(mem,bank,0,0,cancel);
        check(bridge==(expected<0) && bank.left==bridge && bank.pc==pc+(bridge?0:size) &&
              bank.flags==0x8d7 && regs==after,"unexpected MOVZX commit or checked handoff");
    };
    for (unsigned i=0;i<std::size(unsupported);++i) run(code+8*i,-1);
    run(code+128,0x81,8);
    run(site,-1);
    auto* tail=mem.map(code+page,page,5);
    std::memcpy(tail,load+4,2);
    ram[page-1]=0x80;
    run(site,0x80);
    const std::array fence{GpuWriteRange{end-1,1}};
    mem.fence_gpu_pages(fence);
    run(site,-1);
    ram[page-1]=0xff;
    mem.release_gpu_pages();
    run(site,0xff);
    mem.watch_gpu_reads(fence);
    run(site,-1);
    mem.watch_gpu_reads({});
    mem.protect(data,page,FexMemory::gpu_only);
    run(site,-1);
    mem.protect(data,page,4);
    run(site,0xff);
    mem.unmap_data(data,page,[]{});
    run(site,-1);
    auto* replacement=mem.map(data,page,6);
    replacement[page-1]=0x7f;
    run(site,0x7f);
    tail[1]=0xff; // Rewrite only the displacement. Effective address is now unmapped.
    mem.bump_text_epoch();
    run(site,-1);
}

auto state(const Exit& e) {
    return std::tuple{e.reason,e.trap_pc,e.fault_address,std::bit_cast<std::array<uint64_t,12>>(e.state)};
}

void differential(Engine& cpu) {
    auto ref=unicorn();
    struct Case { std::array<uint8_t,9> bytes; unsigned length; };
    constexpr Case cases[]{
        {{0x0f,0xb6,0x04,0x0f},4},                       // EAX,[RDI+RCX]
        {{0x48,0x0f,0xb6,0x3c,0x0f},5},                  // RDI,[RDI+RCX]
        {{0x44,0x0f,0xb6,0x4c,0xcf,0xf9},6},             // R9D,[RDI+RCX*8-7]
        {{0x0f,0xb6,0x8c,0x8f,0xfd,0xff,0xff,0xff},8},   // ECX,[RDI+RCX*4-3]
        {{0x4f,0x0f,0xb6,0x4c,0x48,0xff},6},             // R9,[R8+R9*2-1]
        {{0x0f,0xb6,0x04,0x3d,1,0,0,0},8},              // EAX,[RDI*1+1], no base
        {{0x0f,0xb6,0x47,1},4}                          // EAX,[RDI+1]
    };
    for (auto* engine : {ref.get(),&cpu}) {
        engine->map(code,page,5);
        engine->map(data,page,6);
        check(engine->create({})==0,"unexpected thread index");
    }
    unsigned frame{};
    for (bool fault : {false,true}) {
        for (auto c : cases) {
            c.bytes[c.length]=0xcc;
            for (auto* engine : {ref.get(),&cpu}) engine->write(code,c.bytes);
            for (uint8_t value : {0,127,128,255}) {
                auto run=[&](Engine& e) {
                    e.write(end-1,std::array{value});
                    const auto base=end-2+fault;
                    e.reset_thread(0,{.rip=code,.rax=UINT64_MAX,.rdi=base,.rcx=1,.r8=base,.r9=1});
                    return e.run(0,8,forever);
                };
                const auto a=run(*ref), b=run(cpu);
                check(state(a)==state(b),"Unicorn mismatch");
                check(fault ? b.reason==Reason::fault && b.state.rip==code && b.fault_address==end
                            : b.reason==Reason::service && b.trap_pc==code+c.length,"wrong stop");
            }
        }
        cpu.profile_frame(++frame);
    }
}

// Reverse-scan a page, including the final byte. Every load feeds the sum.
void scan(Engine& cpu, bool benchmark) {
    constexpr uint8_t body[]{
        0x0f,0xb6,0x54,0x0f,0xff, // MOVZX EDX,byte [RDI+RCX-1]
        0x01,0xd6,0x83,0xe9,1,0x75,0xf4,0xcc
    };
    std::array<uint8_t,page> bytes{};
    uint64_t sum{};
    for (unsigned i=0;i<bytes.size();++i) sum+=bytes[i]=uint8_t(i*17+31);
    cpu.map(code,page,5);
    cpu.map(data,page,6);
    cpu.write(code,body);
    cpu.write(data,bytes);
    auto thread=cpu.create({});
    auto run=[&]() {
        cpu.reset_thread(thread,{.rip=code,.rdi=data,.rcx=page});
        auto begin=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        auto e=cpu.run(thread,page*4+1,forever);
        auto elapsed=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-begin;
        check(e.reason==Reason::service && e.trap_pc==code+sizeof(body)-1 && e.state.rsi==sum &&
              e.state.rdx==bytes[0] && !e.state.rcx,"MOVZX page scan");
        return elapsed;
    };
    run();
    cpu.profile_frame(1);
    if (!benchmark) return;
    std::array<uint64_t,31> samples{};
    for (auto& ns : samples) ns=run();
    cpu.profile_frame(2);
    std::sort(samples.begin(),samples.end());
    std::printf("loads=4096 samples=31 median_cpu_ns=%llu p95_cpu_ns=%llu max_cpu_ns=%llu\n",
                samples[15],samples[29],samples[30]);
}
}

int main(int argc, char** argv) try {
    auto engine=fexcore();
    if (argc==2 && std::string_view(argv[1])=="--bench") scan(*engine,true);
    else {
        boundary();
        differential(*engine);
        engine.reset();
        auto loop=fexcore();
        scan(*loop,false);
    }
} catch (const std::exception& error) {
    std::fprintf(stderr,"%s\n",error.what());
    return std::string_view(error.what())=="unicorn_host_cache_unavailable"?77:1;
}
