#include "cpu/cold_compiler.hpp"
#include "cpu/fex_memory.hpp"
#include "ps5/cpu.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <tuple>

using namespace ps5::cpu;
namespace {
#include "service_fixture.inc"

constexpr auto forever = std::chrono::steady_clock::time_point::max();
constexpr uint64_t code = 0x1920000, entry = code+512, data = code+16384;
constexpr uint64_t src = data+4093, dst = data+8192-3, edge = data+16384;
constexpr uint8_t ops[]{
    0xc5,0xfa,0x6f,0xc9,       // vmovdqu xmm1,xmm1 (clear dirty upper half)
    0xc4,0xc1,0x7e,0x6f,0xd0,  // vmovdqu ymm2,ymm8 (high source)
    0xc5,0x70,0x57,0xc1,       // vxorps xmm8,xmm1,xmm1
    0xc5,0xe5,0xef,0xdb,       // vpxor ymm3,ymm3,ymm3
    0xc5,0xd1,0x57,0xe5,       // vxorpd xmm4,xmm5,xmm5
    0xc5,0xfe,0x7f,0xf7,       // vmovdqu ymm7,ymm6
    0xc4,0xc1,0x7a,0x7f,0xf1,  // vmovdqu xmm9,xmm6 (high destination)
    0xc5,0x78,0x10,0xd7,       // vmovups xmm10,xmm7
    0xc5,0x7a,0x10,0x1f,            // vmovss xmm11,[rdi] across a page
    0xc4,0x61,0x7b,0x10,0x67,8,     // vmovsd xmm12,[rdi+8]
    0xc5,0x7a,0x11,0x6e,4,          // vmovss [rsi+4],xmm13
    0xc4,0x61,0x7b,0x11,0x66,32,    // vmovsd [rsi+32],xmm12 across a page
    0xc5,0xf9,0x13,0x56,11,         // vmovlpd [rsi+11],xmm2 (new YMM8 copy)
    0xc4,0x61,0x78,0x13,0x74,0x96,17, // vmovlps [rsi+rdx*4+17],xmm14
    0x8d,0x42,3,               // lea eax,[rdx+3] preserves seed's CMP
    0xcc
};
using Image = std::array<uint8_t, 512>;
void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

auto observe(const Exit& e) {
    return std::tuple{e.reason, e.detail, e.fault_address, e.trap_pc,
                      std::bit_cast<std::array<uint64_t,12>>(e.state)};
}

// Inspect the exact cold boundary before a checked retry can mask a partial
// write. Each unsupported or denied operation must leave every bank intact.
void boundary() {
    cold::Compiler owner;
    check(owner.active(),"missing native compiler");
    FexMemory memory;
    auto* text=memory.map(code,4096,5);
    auto* bytes=memory.map(data,4096,6);
    std::memset(bytes,0x5a,4096);
    constexpr uint8_t cases[][8]{
        {0xc5,0xf0,0x57,0xc2},       // non-identical XOR sources
        {0xc5,0xf2,0x6f,0xc9},       // reserved vvvv on VMOVDQU
        {0xc4,0xe2,0x7e,0x6f,0xc0},  // wrong map
        {0xc5,0xf8,0x28,0x07},       // misaligned VMOVAPS
        {0xc5,0xfe,0x6f,0x07},       // second page missing
        {0xc5,0xfe,0x7f,0x07},
        {0xc5,0xfa,0x10,7},          // missing page on scalar transfers
        {0xc5,0xfa,0x11,7},
        {0xc5,0xfb,0x10,7},
        {0xc5,0xfb,0x11,7},
        // Invalid encodings point inside valid memory, so a width check
        // alone cannot make these negative controls pass.
        {0xc5,0xf2,0x10,0x47,0xe0},   // VMOVSS reserved vvvv
        {0xc4,0xe1,0x73,0x11,0x47,0xe0}, // VMOVSD reserved vvvv
        {0xc5,0xfe,0x10,0x47,0xe0},   // scalar L=1
        {0xc5,0xff,0x11,0x47,0xe0},
        {0xc5,0xfa,0x10,0xc1},        // scalar register merges
        {0xc5,0xfb,0x11,0xc2},
        {0xc5,0xf9,0x7e,0x47,0xe0},   // other short transfers
        {0xc5,0xf9,0xd6,0x47,0xe0},
        {0xc5,0xf0,0x13,0x47,0xe0},   // VMOVLPS reserved vvvv
        {0xc4,0xe1,0x71,0x13,0x47,0xe0}, // VMOVLPD reserved vvvv
        {0xc5,0xfc,0x13,0x47,0xe0},   // L=1
        {0xc5,0xfd,0x13,0x47,0xe0},
        {0xc4,0xe1,0xf9,0x13,0x47,0xe0}, // W=1 outside shared decoder
        {0xc4,0xe2,0x78,0x13,0x47,0xe0}, // not the 0F map
        {0xc5,0xfa,0x13,0x47,0xe0},   // wrong pp
        {0xc5,0xfb,0x13,0x47,0xe0},
        {0xc5,0xf8,0x13,0xc1},        // register form
        {0xc5,0xf9,0x13,0xc1},
        {0xc5,0xf8,0x12,0x47,0xe0},   // low merge loads
        {0xc5,0xf9,0x12,0x47,0xe0},
    };
    static_assert(sizeof(cases)<=256);
    std::memcpy(text,cases,sizeof(cases));
    text[4095]=0xc4;
    std::memcpy(text+256,ops,4); // VMOVDQU xmm1,xmm1
    std::array<uint64_t,16> regs{};
    regs[7]=data+4093;
    const auto before=regs;
    std::array<uint8_t,256> lo,hi;
    lo.fill(0x82);
    hi.fill(0x66);
    const auto old_lo=lo, old_hi=hi;
    uint8_t cancel{};
    arm_native::Bank bank{regs.data(),lo.data(),hi.data(),code,1,0,0x97,0x1fa0,false};
    auto pristine=[&](uint64_t pc) {
        check(bank.pc==pc && bank.left==1 && bank.flags==0x97 && bank.mxcsr==0x1fa0 &&
              !bank.dirty && regs==before && lo==old_lo && hi==old_hi &&
              std::all_of(bytes,bytes+4096,[](uint8_t v){return v==0x5a;}), "partial VEX effect");
    };
    for (unsigned i=0; i<=std::size(cases); ++i) {
        const auto pc=code+(i==std::size(cases)?4095:i*8);
        bank.pc=pc;
        check(owner.run(memory,bank,0,0,cancel),"unsupported VEX accepted");
        pristine(pc);
    }
    bank.pc=code+256;
    cold::VectorInputs sources{};
    check(!owner.run(memory,bank,0,0,cancel,nullptr,&sources) && sources.request==2,
          "wrong lazy source");
    pristine(code+256);
    bank.dirty=2; // A prior instruction owns XMM1. Never reread its paused value.
    sources.request=0;
    check(!owner.run(memory,bank,0,0,cancel,nullptr,&sources) && !sources.request &&
          bank.pc==code+260 && !bank.left && bank.dirty==2, "stale lane transfer");
    auto expected=old_hi;
    std::fill_n(expected.begin()+16,16,0);
    check(hi==expected && lo==old_lo, "aliasing vector write");
}

// A scalar read can end at the very last mapped byte. A denied store
// must retain that dirty value until recovery, with no stale lazy import.
void scalar_boundary(unsigned width) {
    cold::Compiler owner;
    FexMemory memory;
    auto* text=memory.map(code,4096,5);
    auto* bytes=memory.map(data,4096,6);
    const auto prefix=uint8_t(width==4?0x7a:0x7b);
    const uint8_t copy[]{0xc5,prefix,0x10,0x0f, 0xc5,prefix,0x11,0x0e}; // [RDI] -> XMM9 -> [RSI]
    std::memcpy(text,copy,sizeof(copy));
    std::array<uint8_t,4096> expected;
    expected.fill(0x51);
    const uint64_t snan=width==4?0x7f800001:0x7ff0000000000001;
    std::memcpy(expected.data()+expected.size()-width,&snan,width);
    std::memcpy(bytes,expected.data(),4096);
    std::array<uint64_t,16> regs{};
    regs[7]=data+4096-width;
    regs[6]=data+3;
    std::array<uint8_t,256> lo,hi;
    lo.fill(0x8b);
    hi.fill(0xb1);
    auto want_lo=lo, want_hi=hi;
    arm_native::Bank bank{regs.data(),lo.data(),hi.data(),code+4,1,0,0x8d7,0x1fa0,false};
    cold::VectorInputs sources{};
    uint8_t cancel{};
    auto run=[&] { return owner.run(memory,bank,0,0,cancel,nullptr,&sources); };
    constexpr auto bit=1u<<9;
    check(!run() && sources.request==bit && bank.left==1 && bank.pc==code+4,
          "missing scalar store source");
    sources.request=0;
    bank.pc=code;
    bank.left=2;
    const std::array fence{GpuWriteRange{data+4095,1}};
    memory.fence_gpu_pages(fence);
    check(run() && bank.pc==code && bank.left==2 && !bank.dirty && !sources.request &&
          lo==want_lo && hi==want_hi,"fenced scalar load committed");
    memory.release_gpu_pages();
    memory.protect(data,4096,4);
    std::fill_n(want_lo.begin()+9*16,16,0);
    std::fill_n(want_hi.begin()+9*16,16,0);
    std::memcpy(want_lo.data()+9*16,&snan,width);
    check(run() && bank.pc==code+4 && bank.left==1 && bank.dirty==bit && !sources.request &&
          lo==want_lo && hi==want_hi && std::equal(expected.begin(),expected.end(),bytes),
          "read-only page or scalar upper lanes");
    memory.protect(data,4096,6);
    std::memcpy(expected.data()+3,&snan,width);
    check(!run() && bank.pc==code+8 && !bank.left && bank.dirty==bit && !sources.request &&
          bank.flags==0x8d7 && bank.mxcsr==0x1fa0 && lo==want_lo && hi==want_hi &&
          std::equal(expected.begin(),expected.end(),bytes),"scalar recovery or lane clobber");
}

// An eight-byte store ending exactly on the page edge must succeed.
// A single missing or fenced byte must deny the entire operation.
void low_boundary(bool pd) {
    cold::Compiler owner;
    FexMemory memory;
    auto* text=memory.map(code,4096,5);
    auto* bytes=memory.map(data,4096,6);
    const uint8_t stores[]{0xc5,0x78,0x13,0x3f, 0xc4,0x61,0x79,0x13,0x3f}; // XMM15 -> [RDI]
    std::memcpy(text,stores,sizeof(stores));
    std::array<uint8_t,4096> expected;
    expected.fill(0x37);
    std::memcpy(bytes,expected.data(),4096);
    std::array<uint64_t,16> regs{};
    regs[7]=data+4096-8;
    std::array<uint8_t,256> lo,hi;
    for (unsigned i=0; i<lo.size(); ++i) { lo[i]=uint8_t(i); hi[i]=uint8_t(~i); }
    const auto initial_lo=lo, initial_hi=hi;
    const auto pc=code+(pd?4:0);
    arm_native::Bank bank{regs.data(),lo.data(),hi.data(),pc,1,0,0x8d7,0x1fa0,false};
    cold::VectorInputs inputs{};
    uint8_t cancel{};
    auto run=[&] { return owner.run(memory,bank,0,0,cancel,nullptr,&inputs); };
    auto intact=[&] {
        return lo==initial_lo && hi==initial_hi && bank.flags==0x8d7 && bank.mxcsr==0x1fa0 &&
               std::equal(expected.begin(),expected.end(),bytes);
    };
    constexpr auto bit=1u<<15;
    check(!run() && inputs.request==bit && bank.pc==pc && bank.left==1 && !bank.dirty && intact(),
          "missing low-lane source");
    bank.dirty=bit;
    auto denied=[&] {
        check(run() && !inputs.request && bank.pc==pc && bank.left==1 && bank.dirty==bit && intact(),
              "partial low-lane store");
    };
    ++regs[7];
    denied();
    --regs[7];
    memory.fence_gpu_pages(std::array{GpuWriteRange{data+4095,1}});
    denied();
    memory.release_gpu_pages();
    memory.protect(data,4096,4);
    denied();
    memory.protect(data,4096,6);
    std::copy_n(lo.begin()+15*16,8,expected.end()-8);
    check(!run() && !inputs.request && bank.pc==pc+(pd?5:4) && !bank.left && bank.dirty==bit && intact(),
          "low-lane store width or source");
}

// A split-page RIP-relative load and a maximal register run.
void runs() {
    cold::Compiler grouped(true,false), single(false,false);
    FexMemory memory;
    auto* text=memory.map(code,4096,5);
    auto* ram=memory.map(data,8192,6);
    for (unsigned i=0;i<32;++i) ram[src-data+i]=0x41+i;
    constexpr uint8_t load[]{0xc5,0xfe,0x6f,0x05}; // VMOVDQU YMM0,[RIP+disp32]
    std::memcpy(text,load,sizeof(load));
    constexpr int32_t disp=src-(code+8);
    std::memcpy(text+4,&disp,4);
    auto next=[](unsigned n) { return code+8+5*(n-1); };
    for (unsigned to=1;to<16;++to) {
        const auto from=to-1;
        auto* p=text+(next(to)-code);
        *p++=0xc4;
        *p++=0xe1 ^ ((to>>3)<<7) ^ ((from>>3)<<5);
        *p++=to==7?0x7a:0x7e; // One XMM copy clears all subsequent high lanes.
        *p++=0x6f;
        *p=0xc0 | ((to&7)<<3) | (from&7);
    }
    text[next(16)-code]=0xcc;
    // A load, dependent copy, independent lazy source, zero idiom and store.
    constexpr uint8_t mixed[]{
        0xc5,0xfa,0x10,0x07, 0xc5,0xfe,0x6f,0xc8,
        0xc4,0xc1,0x7e,0x6f,0xd7, 0xc5,0xe5,0xef,0xdb,
        0xc5,0xfe,0x7f,0x16,0xcc
    };
    std::memcpy(text+256,mixed,sizeof(mixed));
    struct State {
        std::array<uint8_t,256> lo{},hi{};
        uint64_t pc{},left{};
        uint16_t dirty{},request{};
        bool bridge{};
        bool operator==(const State&) const = default;
    };
    auto run=[&](cold::Compiler& owner,unsigned budget=16,uint64_t stop=0,uint64_t service=0,
                 unsigned cut=0,bool mix=false,uint16_t dirty=0) {
        State s;
        s.lo.fill(0xa7);
        s.hi.fill(0x6d);
        std::array<uint64_t,16> regs{};
        regs[7]=src;
        regs[6]=data+8192-31; // Last byte inaccessible.
        const auto before=regs;
        arm_native::Bank bank{regs.data(),s.lo.data(),s.hi.data(),code+(mix?256:0),budget,0,
                              0x8d7,0x1fa0,false,dirty};
        cold::VectorInputs vectors{};
        // Alias the test cancellation byte to the first lane written by
        // instruction 'cut'. This triggers each acquire without a race.
        uint8_t clear{};
        auto& signal=cut?s.lo[16*(cut-1)]:clear;
        signal=0;
        s.bridge=owner.run(memory,bank,stop,service,signal,nullptr,&vectors);
        check(regs==before && bank.flags==0x8d7 && bank.mxcsr==0x1fa0,"vector run clobber");
        s.pc=bank.pc;
        s.left=bank.left;
        s.dirty=bank.dirty;
        s.request=vectors.request;
        return s;
    };
    const auto& stats=grouped.links();
    auto actual=run(grouped);
    check(actual==run(single) && actual.pc==next(16) && !actual.left && actual.dirty==0xffff &&
          !actual.request && !actual.bridge && stats.vector_plans==1 && stats.vector_planned==16 &&
          stats.vector_runs==1 && stats.vector_instructions==16 && stats.invocations==1 &&
          single.links().invocations==16,"maximal run or invocation count");
    for (unsigned i=1;i<=16;++i) {
        for (unsigned j=0;j<16;++j) {
            const auto k=16*(i-1)+j;
            check(actual.lo[k]==0x41+j && actual.hi[k]==(i<=7?0x51+j:0),"vector run lanes");
        }
        if (i==16) break;
        const auto cancelled=run(grouped,16,0,0,i);
        check(cancelled==run(single,16,0,0,i) && cancelled.pc==next(i) &&
              cancelled.left==16-i && cancelled.dirty==(1u<<i)-1,"vector cancellation");
        check(run(grouped,i)==run(single,i) &&
              run(grouped,16,next(i))==run(single,16,next(i)) &&
              run(grouped,16,0,next(i))==run(single,16,0,next(i)),"vector cut");
    }
    check(stats.vector_cuts==15 && stats.vector_splits && !stats.vector_lazy,"vector cuts counted");
    auto mixed_run=[&](cold::Compiler& owner,uint16_t dirty=0) { return run(owner,5,0,0,0,true,dirty); };
    memory.fence_gpu_pages(std::array{GpuWriteRange{data+4096,1}});
    auto denied=mixed_run(grouped);
    check(denied==mixed_run(single) && denied.bridge && denied.pc==code+256 &&
          !denied.request && !denied.dirty && denied.left==5,"lazy import before load denial");
    memory.release_gpu_pages();
    auto lazy=mixed_run(grouped);
    check(lazy==mixed_run(single) && lazy.pc==code+264 && lazy.left==3 && lazy.dirty==3 &&
          lazy.request==0x8000 && stats.vector_lazy,"lazy suffix import");
    const auto invocations=stats.invocations;
    auto prior=mixed_run(grouped,0x8000);
    check(prior==mixed_run(single,0x8000) && prior.bridge && prior.pc==code+273 &&
          prior.left==1 && prior.dirty==0x800f && !prior.request &&
          stats.invocations==invocations+1,"dirty suffix or second proof");
}

struct Test {
    Engine& cpu;
    Image seed;
    std::array<uint8_t,48> guard{};
    unsigned id;
    Registers initial{.rip=code, .rsp=data+12288, .rdi=src, .rsi=dst-32, .rdx=1, .r8=entry};
    explicit Test(Engine& cpu) : cpu(cpu) {
        cpu.map(code,4096,5);
        cpu.map(data,16384,6);
        cpu.write(code,service_seed);
        cpu.write(entry,ops);
        cpu.write(entry+sizeof(ops),service_dump);
        cpu.write(entry+256,std::array<uint8_t,40>{
            0xc5,0xfe,0x6f,7,0xcc, 0xc5,0xfe,0x7f,7,0xcc,
            0xc5,0xfa,0x10,7,0xcc, 0xc5,0xfa,0x11,7,0xcc,
            0xc5,0xfb,0x10,7,0xcc, 0xc5,0xfb,0x11,7,0xcc,
            0xc5,0xf8,0x13,7,0xcc, 0xc5,0xf9,0x13,7,0xcc});
        guard.fill(0xad);
        cpu.write(dst-32,guard);
        for (unsigned i=0; i<seed.size(); ++i) seed[i]=uint8_t(1+17*i+11*(i/32));
        // A signaling NaN is payload. No FP arithmetic or MXCSR changes.
        constexpr uint32_t snan=0x7f800001;
        std::memcpy(seed.data(),&snan,4);
        cpu.write(src,seed);
        id=cpu.create(initial);
    }

    Exit step(unsigned split=0) {
        cpu.reset_thread(id,initial);
        if (split) check(cpu.run(id,split,forever).reason==Reason::budget, "budget cut");
        auto e=cpu.run(id,128,forever);
        check(e.reason==Reason::service && e.trap_pc==entry+sizeof(ops)-1 && e.state.rax==4,
              "vector to integer service");
        return e;
    }
    void stores() {
        // Check neighbors before the service dump reuses part of the area.
        auto expected=guard, actual=guard;
        std::copy_n(seed.begin()+13*32,4,expected.begin()+4);
        std::copy_n(seed.begin()+8*32,8,expected.begin()+11);
        std::copy_n(seed.begin()+14*32,8,expected.begin()+21);
        std::copy_n(seed.begin()+8,8,expected.begin()+32);
        cpu.read(dst-32,actual);
        check(actual==expected,"scalar store width or source");
    }
    auto dump() {
        const auto e=cpu.run(id,64,forever);
        check(e.reason==Reason::service && (e.state.rcx&0x8d5)==0x95, "vector clobbered flags");
        Image bytes{};
        cpu.read(dst,bytes);
        auto expected=seed;
        auto src_reg=[&](unsigned i){return seed.begin()+32*i;};
        auto out=[&](unsigned i){return expected.begin()+32*i;};
        std::fill_n(out(1)+16,16,0);
        std::copy_n(src_reg(8),32,out(2));
        for (unsigned i:{3u,4u,8u}) std::fill_n(out(i),32,0);
        std::copy_n(src_reg(6),32,out(7));
        for (unsigned i:{9u,10u}) {
            std::copy_n(src_reg(6),16,out(i));
            std::fill_n(out(i)+16,16,0);
        }
        std::copy_n(seed.begin(),4,out(11));
        std::fill_n(out(11)+4,28,0);
        std::copy_n(seed.begin()+8,8,out(12));
        std::fill_n(out(12)+8,24,0);
        check(bytes==expected,"vector lane mismatch");
        return std::tuple{observe(e),cpu.jump_state(id).mxcsr,bytes};
    }
    auto fault(unsigned which) {
        const auto pc=entry+256+5*which;
        const auto valid=which<2?12:which<4?3:7;
        std::array<uint8_t,12> tail;
        tail.fill(0x5a);
        cpu.write(edge-tail.size(),tail);
        cpu.reset_thread(id,{.rip=pc,.rdi=edge-valid});
        auto e=cpu.run(id,64,forever);
        check(e.reason==Reason::fault && e.state.rip==pc,"faulting vector PC");
        std::array<uint8_t,12> actual;
        cpu.read(edge-tail.size(),actual);
        check(actual==tail,"partial vector store");
        return observe(e);
    }
};
}

int main(int argc, char** argv) try {
    check(argc==1 || (argc==2 && std::string_view(argv[1])=="--bench"), "usage: cold_vex_test [--bench]");
    auto oracle=unicorn(), trial=fexcore();
    if (argc==1 && arm_native_active(*trial)) {
        boundary();
        scalar_boundary(4);
        scalar_boundary(8);
        low_boundary(false);
        low_boundary(true);
        runs();
    }
    enable_native_instruction_guard(*trial);
    Test a{*oracle}, b{*trial};
    check(observe(a.step())==observe(b.step()),"initial service");
    a.stores();
    b.stores();
    trial->profile_frame(1);
    constexpr unsigned n=128;
    auto start=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    for (unsigned i=0;i<n;++i) b.step();
    auto elapsed=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-start;
    trial->profile_frame(2);
    check(a.dump()==b.dump(),"post-service state");
    for (unsigned split=1;split<=34;++split) {
        check(observe(a.step(split))==observe(b.step(split)), "split service");
        check(a.dump()==b.dump(), "split state");
    }
    for (unsigned i=0;i<8;++i)
        check(a.fault(i)==b.fault(i),"vector fault");
    trial->profile_frame(3);
    std::printf("calls=%u cpu_ns=%llu\n",n,elapsed);
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
