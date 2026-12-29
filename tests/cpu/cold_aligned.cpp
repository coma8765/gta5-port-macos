#include "cpu/cold_compiler.hpp"
#include "cpu/fex_memory.hpp"
#include "ps5/cpu.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <stdexcept>
#include <string_view>
#include <tuple>

using namespace ps5::cpu;
namespace {
constexpr uint64_t code=0x19e0000, data=code+16384, dest=data+512, dump=data+768;
constexpr uint64_t edge=data+4096, ro=data+16384;
constexpr auto forever=std::chrono::steady_clock::time_point::max();
constexpr unsigned cases=6;
void check(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }

struct Move {
    const unsigned i;
    unsigned width() const { return i%2?32:16; }
    uint64_t pc() const { return code+64*i; }
    uint8_t control() const { return 0x78 | (i>=2) | (i%2<<2); }
    uint8_t load() const { return i>=4?0x6f:0x28; }
    uint8_t store() const { return i>=4?0x7f:0x29; }
    auto image() const {
        return std::array<uint8_t,33>{
            0xc5,0x7e,0x6f,1,             // Seed YMM8 and YMM9 with nonzero high halves.
            0xc5,0x7e,0x6f,0x49,32,
            0xc5,control(),load(),7,      // Aligned load into XMM8 or YMM8.
            0xc4,0x61,control(),store(),0x0e, // Independent store of XMM9 or YMM9.
            0xc5,control(),store(),0x46,64,   // Dependent store of XMM8 or YMM8.
            0xc5,0x7e,0x7f,2,             // Dump complete YMM8 and YMM9.
            0xc5,0x7e,0x7f,0x4a,32,
            0xcc
        };
    }
};

// Inspect the native handoff before the checked engine can repair state.
void boundary() {
    cold::Compiler owner;
    FexMemory mem;
    auto* text=mem.map(code,4096,5);
    auto* bytes=mem.map(data,4096,6);
    std::memset(bytes,0xa5,4096);
    for (unsigned i=0;i<cases;++i) {
        Move m{i};
        auto image=m.image();
        std::memcpy(text+64*i,image.data(),image.size());
        image[10]^=8; // Reserved vvvv in a memory load.
        image[15]^=8; // Same in the store's three-byte prefix.
        std::memcpy(text+512+64*i,image.data(),image.size());
    }
    for (unsigned i=0;i<cases;++i) for (bool store:{false,true}) {
        Move m{i};
        const auto pc=m.pc()+(store?13:9);
        std::array<uint8_t,256> lo,hi;
        lo.fill(0x82);
        hi.fill(0x66);
        const auto old_lo=lo, old_hi=hi;
        std::array<uint64_t,16> regs{};
        auto decline=[&](uint64_t start, uint64_t address) {
            regs[7]=regs[6]=address;
            const auto before=regs;
            uint8_t cancel{};
            arm_native::Bank bank{regs.data(),lo.data(),hi.data(),start,1,0,0x8d7,0x1fa0,false};
            cold::VectorInputs lazy{};
            auto* sources=address%m.width()?&lazy:nullptr;
            check(owner.run(mem,bank,0,0,cancel,nullptr,sources) && !lazy.request &&
                  bank.pc==start && bank.left==1 &&
                  bank.flags==0x8d7 && bank.mxcsr==0x1fa0 && !bank.dirty && regs==before &&
                  lo==old_lo && hi==old_hi &&
                  std::all_of(bytes,bytes+4096,[](uint8_t v){return v==0xa5;}),"partial VMOV effect");
        };
        decline(pc,data+m.width()/2);
        decline(pc+512,data);
        const std::array fence{GpuWriteRange{data+m.width()-1,1}};
        mem.fence_gpu_pages(fence);
        decline(pc,data);
        mem.release_gpu_pages();
    }
}

auto observe(const Exit& e) {
    return std::tuple{e.reason,e.detail,e.fault_address,e.trap_pc,
                      std::bit_cast<std::array<uint64_t,12>>(e.state)};
}

struct Test {
    Engine& cpu;
    std::array<uint8_t,64> seed{}, source{};
    std::array<uint8_t,160> guard{};
    unsigned id;
    explicit Test(Engine& engine):cpu(engine) {
        cpu.map(code,4096,5);
        cpu.map(data,4096,6);
        cpu.map(ro,4096,4);
        for (unsigned i=0;i<cases;++i) cpu.write(Move{i}.pc(),Move{i}.image());
        for (unsigned i=0;i<64;++i) {
            seed[i]=1+i;
            source[i]=0x80+i;
        }
        cpu.write(data,seed);
        cpu.write(edge-64,source);
        cpu.write(ro,seed);
        guard.fill(0xad);
        id=cpu.create({.rip=code});
    }
    Exit step(Move m,uint64_t from,uint64_t to,unsigned split=0) {
        cpu.reset_thread(id,{.rip=m.pc(),.rdi=from,.rsi=to,.rdx=dump,.rcx=data});
        if (split) check(cpu.run(id,split,forever).reason==Reason::budget,"budget cut");
        return cpu.run(id,16,forever);
    }
    auto success(Move m,unsigned split=0) {
        cpu.write(dest-32,guard);
        const auto e=step(m,edge-m.width(),dest,split);
        check(e.reason==Reason::service && e.trap_pc==m.pc()+32,"aligned VMOV service");
        auto expected=guard, actual=guard;
        std::copy_n(seed.begin()+32,m.width(),expected.begin()+32);
        std::copy_n(source.end()-m.width(),m.width(),expected.begin()+96);
        cpu.read(dest-32,actual);
        check(actual==expected,"aligned VMOV width");
        auto regs=seed;
        std::fill_n(regs.begin(),32,0);
        std::copy_n(source.end()-m.width(),m.width(),regs.begin());
        std::array<uint8_t,64> got{};
        cpu.read(dump,got);
        check(regs==got,"VMOV destination or store source high lanes");
        return std::tuple{observe(e),cpu.jump_state(id).mxcsr,actual,got};
    }
    auto fault(Move m,bool store,uint64_t bad) {
        cpu.write(dest-32,guard);
        auto e=step(m,store?edge-m.width():bad,store?bad:dest);
        check(e.reason==Reason::fault && e.state.rip==m.pc()+(store?13:9) && e.fault_address==bad,
              "imprecise aligned VMOV fault");
        if (bad%m.width())
            check(e.detail==(m.i>=4?"unaligned_vmovdqa":"unaligned_vmovaps"),"alignment priority");
        auto actual=guard;
        cpu.read(dest-32,actual);
        std::array<uint8_t,64> protected_data{};
        cpu.read(ro,protected_data);
        check(actual==guard && protected_data==seed,"fault changed memory");
        return observe(e);
    }
};
}

int main(int argc,char** argv) try {
    const bool bench=argc==2 && std::string_view(argv[1])=="--bench";
    auto trial=fexcore(), oracle=unicorn();
    if (!arm_native_active(*trial)) return 77;
    enable_native_instruction_guard(*trial);
    Test a{*oracle}, b{*trial};
    for (unsigned i=0;i<cases;++i)
        check(a.success({i})==b.success({i}),"VMOV reference");
    trial->profile_frame(1);
    const auto start=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    for (unsigned n=0;n<64;++n) for (unsigned i=0;i<cases;++i) {
        Move m{i};
        auto e=b.step(m,edge-m.width(),dest);
        check(e.reason==Reason::service,"warm VMOV");
    }
    const auto elapsed=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-start;
    trial->profile_frame(2);
    std::printf("steps=%u cpu_ns=%llu\n",64*cases,elapsed);
    if (bench) return 0;
    boundary();
    for (unsigned i=0;i<cases;++i) {
        Move m{i};
        for (unsigned split=1;split<=7;++split)
            check(a.success(m,split)==b.success(m,split),"VMOV split");
        for (bool store:{false,true}) {
            auto inaccessible=store?ro:edge;
            for (auto bad:{dest+m.width()/2,inaccessible+1,inaccessible})
                check(a.fault(m,store,bad)==b.fault(m,store,bad),"VMOV fault");
        }
    }
    trial->profile_frame(3);
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
