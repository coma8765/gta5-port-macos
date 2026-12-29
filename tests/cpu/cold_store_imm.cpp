// Exact MOV immediate stores before checked handoff and against Unicorn.
#include "cpu/cold_compiler.hpp"
#include "cpu/cold_trace.hpp"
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
constexpr uint64_t code=0x180000, page=4096, data=0x200000, edge=data+page;
constexpr auto forever=std::chrono::steady_clock::time_point::max();
void check(bool ok,const char* why) { if (!ok) throw std::runtime_error(why); }

struct Store { uint8_t bytes[8]; unsigned length,width; uint64_t value; };
constexpr Store forms[]{
    {{0xc6,0,0x80},3,1,0x80},
    {{0x66,0xc7,0,0x12,0x80},5,2,0x8012},
    {{0xc7,0,0x78,0x56,0x34,0x80},6,4,0x80345678},
    {{0x48,0xc7,0,0x78,0x56,0x34,0x80},7,8,0xffffffff80345678ull},
};

void boundary() {
    cold::Compiler owner;
    FexMemory memory;
    auto* text=memory.map(code,page,5);
    auto* ram=memory.map(data,2*page,6);
    for (unsigned i=0;i<std::size(forms);++i)
        std::copy_n(forms[i].bytes,forms[i].length,text+16*i);
    constexpr uint8_t refused[][8]{
        {0xc6,8,1}, {0xc7,8,1}, {0xc7,0xf8,1}, {0xc6,0xc0,1}, {0xc7,0xc0,1},
        {0xf0,0xc7,0,1}, {0x64,0xc6,0,1}, {0x67,0xc6,0,1}, {0x66,0x48,0xc7,0,1}
    };
    std::memcpy(text+128,refused,sizeof(refused));
    std::copy_n(forms[3].bytes,6,text+page-6);
    auto run=[&](unsigned offset,uint64_t address,const Store* form=nullptr) {
        std::array<uint64_t,16> regs{};
        regs.fill(0xbaadf00d);
        regs[0]=address;
        const auto before=regs;
        std::array<uint8_t,2*page> expected;
        expected.fill(0xa5);
        std::memset(ram,0xa5,expected.size());
        if (form) std::memcpy(expected.data()+(address-data),&form->value,form->width);
        uint8_t cancel{};
        arm_native::Bank bank{regs.data(),nullptr,nullptr,code+offset,1,0,0xad7,0,false};
        check(owner.run(memory,bank,0,0,cancel)==!form && regs==before && bank.flags==0xad7 &&
              bank.pc==code+offset+(form?form->length:0) && bank.left==!form &&
              std::equal(expected.begin(),expected.end(),ram),"incorrect immediate store or partial write");
    };
    for (unsigned i=0;i<std::size(refused);++i) run(128+8*i,data);
    run(page-6,data);
    const std::array watch{GpuWriteRange{edge,1}};
    for (unsigned i=0;i<std::size(forms);++i) {
        const auto& f=forms[i];
        const auto split=edge-f.width+1;
        run(16*i,edge-f.width,&f);
        run(16*i,split,&f);
        memory.watch_gpu_reads(watch);
        run(16*i,split);
        memory.watch_gpu_reads({});
        run(16*i,split,&f);
        memory.fence_gpu_pages(watch);
        run(16*i,split);
        memory.release_gpu_pages();
        memory.protect(edge,page,4);
        run(16*i,split);
        memory.protect(edge,page,FexMemory::gpu_only);
        run(16*i,split);
        memory.protect(edge,page,6);
        run(16*i,split,&f);
        run(16*i,split+page);
        run(16*i,UINT64_MAX);
        run(16*i,code);
    }
}

void differential(Engine& cpu) {
    constexpr auto entry=code+page-11, dst=edge-4;
    uint8_t body[]{
        0x83,0xf9,1,                  // CMP ECX,1
        0xc6,0,0x80,                  // MOV byte [RAX],128
        0x66,0x43,0xc7,0x44,0x48,0xfb,0x12,0x80, // word [R8+R9*2-5], split fetch and data
        0xc7,4,0x36,0x78,0x56,0x34,0x80,         // dword [RSI+RSI]
        0x48,0xc7,5,0,0,0,0,0x78,0x56,0x34,0x80, // qword [RIP+disp32]
        0x48,0xc7,0x47,26,0xff,0xff,0xff,0x7f,    // qword [RDI+26],INT32_MAX
        0x48,0xc7,0x47,35,0,0,0,0,                // qword [RDI+35],0
        0x9c,0x59,0xcc // PUSHFQ, POP RCX, INT3
    };
    constexpr int32_t disp=dst+13-(entry+32);
    std::memcpy(body+24,&disp,4);
    auto oracle=unicorn();
    for (auto* e:{&cpu,oracle.get()}) {
        e->map(code,2*page,5);
        e->map(data,4*page,6);
        e->write(entry,body);
        e->create({});
    }
    std::array<uint8_t,48> expected;
    expected.fill(0xa5);
    auto put=[&](unsigned offset,uint64_t value,unsigned width) {
        std::memcpy(expected.data()+offset,&value,width);
    };
    put(0,0x80,1);
    put(3,0x8012,2);
    put(8,0x80345678,4);
    put(13,0xffffffff80345678ull,8);
    put(26,INT32_MAX,8);
    put(35,0,8);
    auto run=[&](Engine& e,unsigned cut) {
        auto area=expected;
        area.fill(0xa5);
        e.write(dst,area);
        e.reset_thread(0,{.rip=entry,.rsp=data+4*page,.rax=dst,.rdi=dst,.rsi=(dst+8)/2,.r8=dst,.r9=4});
        if (cut) check(e.run(0,cut,forever).reason==Reason::budget,"store budget");
        e.read(dst,area);
        auto r=e.run(0,32,forever);
        auto actual=area;
        e.read(dst,actual);
        check(r.reason==Reason::service && r.trap_pc==entry+sizeof(body)-1 &&
              (r.state.rcx&0x8d5)==0x95 && actual==expected,"store bytes, flags or trap");
        return std::pair{std::bit_cast<std::array<uint64_t,12>>(r.state),area};
    };
    for (unsigned cut=0;cut<=7;++cut)
        check(run(cpu,cut)==run(*oracle,cut),"store differential");

    constexpr uint64_t end=data+4*page;
    // Also test a twelve-byte instruction crossing an executable page.
    // Its indexed address is R8 + RSI + 32.
    constexpr uint8_t indexed[]{0x49,0xc7,0x84,0x30,32,0,0,0,0xff,0,0,0};
    for (unsigned mode=0;mode<3;++mode) {
        if (mode==1) for (auto* e:{&cpu,oracle.get()}) enable_native_instruction_guard(*e);
        if (mode==2) for (auto* e:{&cpu,oracle.get()}) e->map(end,page,4);
        auto fault=[&](Engine& e,std::span<const uint8_t> bytes,unsigned width) {
            std::array<uint8_t,8> guard{};
            guard.fill(0xa5);
            e.write(end-8,guard);
            const auto pc=bytes.size()==sizeof(indexed)?code+page-1:code;
            e.write(pc,bytes);
            const auto address=end-width+1;
            e.reset_thread(0,{.rip=pc,.rax=address,.rsi=5,.r8=address-37});
            auto r=e.run(0,2,forever);
            std::array<uint8_t,8> tail{};
            e.read(end-8,tail);
            check(r.reason==Reason::fault && r.state.rip==pc && r.state.rax==address &&
                  r.detail==(mode==2?"write_protected":"write_unmapped"),"split store fault");
            check(tail==guard && r.fault_address==end,"partial checked store or fault address");
        };
        for (auto* e:{&cpu,oracle.get()}) {
            for (const auto& f:forms) fault(*e,{f.bytes,f.length},f.width);
            fault(*e,indexed,8);
        }
    }
}

struct Sink final : cold::Trace {
    void interval(const char*,uint64_t,uint64_t) override {}
    void miss(uint64_t,const char*,uint64_t) override {}
    ~Sink() override { cold::observer=nullptr; }
};

// Each first visit begins at a distinct store PC. INT3 fixes the suffix.
void benchmark(Engine& cpu) {
    constexpr unsigned n=128;
    std::array<uint8_t,16*n> image{};
    std::array<uint8_t,8*n> expected{};
    for (unsigned i=0;i<n;++i) {
        const auto& f=forms[i%4];
        auto* p=std::copy_n(f.bytes,f.length,image.data()+16*i);
        *p=0xcc;
        std::memcpy(expected.data()+8*i,&f.value,f.width);
    }
    cpu.map(code,page,5);
    cpu.map(data,page,6);
    cpu.write(code,image);
    auto id=cpu.create({});
    auto run=[&] {
        std::array<uint8_t,8*n> bytes{};
        cpu.write(data,bytes);
        const auto begin=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        for (unsigned i=0;i<n;++i) {
            cpu.reset_thread(id,{.rip=code+16*i,.rax=data+8*i});
            auto e=cpu.run(id,2,forever);
            check(e.reason==Reason::service && e.trap_pc==code+16*i+forms[i%4].length,
                  "store benchmark trap");
        }
        const auto elapsed=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-begin;
        cpu.read(data,bytes);
        check(bytes==expected,"store benchmark bytes");
        return elapsed;
    };
    const auto first=run();
    cpu.profile_frame(1);
    std::array<uint64_t,15> samples{};
    for (auto& t:samples) t=run();
    cpu.profile_frame(2);
    std::sort(samples.begin(),samples.end());
    std::printf("stores=%u first_cpu_ns=%llu warm_cpu_ns=%llu\n",n,first,samples[7]);
}
}

int main(int argc,char** argv) try {
    Sink sink;
    if (argc==2 && std::string_view(argv[1])=="--diagnose") cold::observer=&sink;
    auto cpu=fexcore();
    check(arm_native_active(*cpu),"cold compiler inactive");
    if (argc==2) benchmark(*cpu);
    else {
        boundary();
        differential(*cpu);
    }
} catch (const std::exception& error) {
    std::fprintf(stderr,"cold_store_imm %s\n",error.what());
    return std::string_view(error.what())=="unicorn_host_cache_unavailable"?77:1;
}
