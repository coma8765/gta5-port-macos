// Compare byte and word MOV against the exact bank, then an independent guest.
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
constexpr uint64_t code=0x180000, data=0x100020000, page=4096, seed=0x81726354a5b6c7d8;
constexpr auto forever=std::chrono::steady_clock::time_point::max();
void check(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }

void lanes() {
    FexMemory memory;
    auto* text=memory.map(code,page,5);
    auto* ram=memory.map(data,2*page,6);
    cold::Compiler owner;
    check(owner.active(),"missing cold compiler");
    std::array<uint64_t,16> regs{};
    uint8_t cancel{};
    arm_native::Bank bank{regs.data(),nullptr,nullptr,code,1,0,0x8d7,0,false};
    // Include empty REX, REX.W on byte operations, AH through BH without
    // REX, all extended fields, and source/destination aliases of base/index.
    for (unsigned width : {1,2}) for (int prefix=-1;prefix<(width==1?16:8);++prefix)
    for (unsigned field=0;field<8;++field) for (bool store : {false,true}) {
        const auto rex=prefix<0 ? 0u : 0x40u+prefix;
        unsigned n{};
        if (width==2) text[n++]=0x66;
        if (rex) text[n++]=rex;
        text[n++]=(store?0x88:0x8a)+(width-1);
        text[n++]=0x44 | (field<<3);
        text[n++]=0x77; // [RDI or R15 + (RSI or R14)*2 - 3]
        text[n++]=0xfd;
        memory.bump_text_epoch();
        for (unsigned i=1;i<=width;++i) {
            auto offset=page-i; // Last byte, aligned word and straddling word.
            std::array<uint8_t,4> bytes{0x55,0xff,0x80,0x31};
            std::memcpy(ram+offset-1,bytes.data(),bytes.size());
            for (unsigned j=0;j<16;++j) regs[j]=seed+j;
            regs[(rex&1)?15:7]=data+offset-3;
            regs[(rex&2)?14:6]=3;
            const bool high=width==1 && !rex && field>=4;
            const unsigned reg=high ? field-4 : field+((rex&4)?8:0);
            const unsigned shift=high?8:0;
            auto expected=regs;
            if (store) {
                bytes[1]=uint8_t(regs[reg]>>shift);
                if (width==2) bytes[2]=uint8_t(regs[reg]>>8);
            } else {
                const auto mask=(width==1?0xffull:0xffffull)<<shift;
                const auto value=(width==1?0xffull:0x80ffull)<<shift;
                expected[reg]=(regs[reg]&~mask)|value;
            }
            bank.pc=code;
            bank.left=1;
            check(!owner.run(memory,bank,0,0,cancel) && bank.pc==code+n && !bank.left &&
                  bank.flags==0x8d7 && regs==expected &&
                  !std::memcmp(ram+offset-1,bytes.data(),bytes.size()),"narrow lane mismatch");
        }
    }

    // The second byte is denied. The first byte must remain untouched.
    constexpr uint8_t reject[][6]{
        {0x66,0x89,7}, {0x66,0x8b,7}, {0xf0,0x8a,0xc4}, {0x66,0x48,0x89,0xc1},
        {0x64,0x8a,7}, {0x67,0x88,7}, {0x66,0x48,0x8b,7}, {0xf0,0x88,7}
    };
    std::memcpy(text,reject,sizeof(reject));
    memory.bump_text_epoch();
    regs[7]=data+page-1;
    regs[0]=seed;
    auto denied=[&](unsigned slot) {
        bank.pc=code+slot*sizeof(reject[0]);
        bank.left=1;
        const auto before=regs;
        std::array<uint8_t,2> bytes{};
        std::memcpy(bytes.data(),ram+page-1,2);
        check(owner.run(memory,bank,0,0,cancel) && bank.pc==code+slot*sizeof(reject[0]) &&
              bank.left==1 && bank.flags==0x8d7 && regs==before &&
              !std::memcmp(ram+page-1,bytes.data(),2),"partial narrow effect");
    };
    for (unsigned i=2;i<std::size(reject);++i) denied(i);
    memory.protect(data+page,page,4);
    denied(0);
    memory.protect(data+page,page,6);
    memory.fence_gpu_pages(std::array{GpuWriteRange{data+page,1}});
    denied(0);
    denied(1);
    memory.release_gpu_pages();
    check(!owner.run(memory,bank,0,0,cancel) && !bank.left &&
          (regs[0]>>16)==(seed>>16),"word after GPU release");
}

void differential(Engine& cpu) {
    constexpr uint8_t body[]{
        0x8a,0x24,0x0f,0x88,0x24,0x0e,               // AH via SIB
        0x40,0x8a,0x67,4,0x40,0x88,0x66,4,           // SPL via base + disp8
        0x66,0x44,0x8b,0x4c,0x4f,1,                  // R9W across two guest pages
        0x66,0x44,0x89,0x4c,0x4e,1,
        0x66,0x8b,0x3f,0xcc,                         // DI aliases [RDI]
        0x66,0x8b,0x07,0xcc                          // Fault on second byte
    };
    auto oracle=unicorn();
    auto entry=code+page-17; // Split the extended-register instruction.
    for (auto* e : {oracle.get(),&cpu}) {
        e->map(code,page*2,5);
        e->map(data,page*4,6);
        e->write(entry,body);
        e->create({});
    }
    auto run=[&](Engine& engine, unsigned cut, bool fault) {
        constexpr auto src=data+page-8, dst=data+3*page-8;
        std::array<uint8_t,16> bytes{};
        for (unsigned i=0;i<bytes.size();++i) bytes[i]=uint8_t(39*i+17);
        engine.write(src,bytes);
        bytes.fill(0x5a);
        engine.write(dst,bytes);
        const auto start=fault?entry+sizeof(body)-4:entry;
        engine.reset_thread(0,{.rip=start,.rsp=data+page,.rax=seed,
                               .rdi=fault?data+4*page-1:src,.rsi=dst,.rcx=3,.r9=seed});
        if (cut) check(engine.run(0,cut,forever).reason==Reason::budget,"budget cut");
        auto e=engine.run(0,16,forever);
        if (fault) check(e.reason==Reason::fault && e.state.rip==start && e.state.rax==seed,
                         "unmapped second byte");
        else check(e.reason==Reason::service && e.trap_pc==entry+sizeof(body)-5,"service");
        engine.read(dst,bytes);
        return std::tuple{e.trap_pc,e.fault_address,std::bit_cast<std::array<uint64_t,12>>(e.state),bytes};
    };
    for (unsigned cut=0;cut<=7;++cut)
        check(run(cpu,cut,false)==run(*oracle,cut,false),"partial register differential");
    cpu.profile_frame(1);
    check(run(cpu,0,true)==run(*oracle,0,true),"fault differential");
    cpu.profile_frame(2);
}

void copy(Engine& cpu, bool half) {
    // Copy [RDI+RCX*width-width] to [RSI+RCX*width-width] via AL or AX.
    constexpr uint8_t bytes[]{0x8a,0x44,0x0f,0xff,0x88,0x44,0x0e,0xff,0x83,0xe9,1,0x75,0xf3,0xcc};
    constexpr uint8_t words[]{0x66,0x8b,0x44,0x4f,0xfe,0x66,0x89,0x44,0x4e,0xfe,
                              0x83,0xe9,1,0x75,0xf1,0xcc};
    constexpr unsigned n=4096;
    std::array<uint8_t,n*2> input{}, output{};
    for (unsigned i=0;i<input.size();++i) input[i]=uint8_t(17*i+31);
    constexpr auto dest=data+2*page;
    cpu.map(code,page,5);
    cpu.map(data,4*page,6);
    cpu.write(code,half?std::span<const uint8_t>(words):std::span<const uint8_t>(bytes));
    cpu.write(data,input);
    auto id=cpu.create({});
    auto run=[&] {
        cpu.reset_thread(id,{.rip=code,.rax=seed,.rdi=data,.rsi=dest,.rcx=n});
        auto start=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        auto e=cpu.run(id,n*4+1,forever);
        auto elapsed=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-start;
        check(e.reason==Reason::service && !e.state.rcx &&
              e.state.rax==(half?(seed&~65535ull)+0x301f:(seed&~255ull)+0x1f),"copy exit");
        return elapsed;
    };
    run();
    cpu.profile_frame(1);
    std::array<uint64_t,31> samples{};
    for (auto& ns : samples) ns=run();
    cpu.profile_frame(2);
    cpu.read(dest,output);
    if (!half) std::fill(input.begin()+n,input.end(),0);
    check(input==output,"copy contents");
    std::sort(samples.begin(),samples.end());
    std::printf("width=%d iterations=4096 median_cpu_ns=%llu p95_cpu_ns=%llu max_cpu_ns=%llu\n",
                half?2:1,samples[15],samples[29],samples[30]);
}
}

int main(int argc, char** argv) try {
    auto engine=fexcore();
    check(arm_native_active(*engine),"cold compiler inactive");
    if (argc==2 && std::string_view(argv[1])=="--bench") {
        copy(*engine,false);
        engine.reset();
        copy(*fexcore(),true);
    } else {
        lanes();
        differential(*engine);
    }
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return std::string_view(e.what())=="unicorn_host_cache_unavailable"?77:1;
}
