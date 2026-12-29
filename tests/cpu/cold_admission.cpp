// A real checked handoff and a native RAM cycle. Neither can enter C9.
#include "cpu/cold_trace.hpp"
#include "cpu/cold_cycles.hpp"
#include "cpu/cold_compiler.hpp"
#include "cpu/fex_memory.hpp"
#include "ps5/cpu.hpp"
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string_view>

using namespace ps5::cpu;
namespace {
struct Sink final : cold::Trace {
    void interval(const char*, uint64_t, uint64_t) override {}
    void miss(uint64_t, const char*, uint64_t) override {}
};
constexpr uint64_t code=0x180000, data=code+16384;
constexpr auto forever=std::chrono::steady_clock::time_point::max();

// ADD ESI,EDX / SUB ECX,1 / JNZ back. The source is either preset or
// loaded from ordinary writable RAM. LAHF writes AH outside that chain.
constexpr uint8_t ram[]{0x8b,0x17,0x01,0xd6,0x83,0xe9,1,0x75,0xf7,0xcc};
constexpr uint8_t checked[]{0x8b,0x17,0x9f,0x01,0xd6,0x83,0xe9,1,0x75,0xf6,0xcc};
constexpr uint8_t vector[]{0xc5,0xf8,0x57,0xc0,0x01,0xd6,0x83,0xe9,1,0x75,0xf5,0xcc};
constexpr uint8_t multi[]{0x8b,0x17,0x8b,0x17,0x01,0xd6,0x83,0xe9,1,0x75,0xf5,0xcc};
constexpr uint8_t ja[]{0x01,0xd6,0x83,0xe9,1,0x77,0xf9,0xcc};
constexpr uint8_t count[]{0x01,0xd6,0x83,0xe9,1,0x75,0xf9,0xcc};
constexpr uint8_t flags[]{0x83,0xe9,1,0x75,0xfe}; // JNZ reads ZF defined outside its own leaf.
constexpr uint8_t address[]{0x8d,0x12,0x01,0xd6,0x83,0xe9,1,0x75,0xf7,0xcc};
// Jump forward, back to an unvisited ADD, then to INT3. A hot backwards
// edge across calls is not a repeated cycle within any call.
constexpr uint8_t acyclic[]{0xeb,7,0x01,0xd6,0x83,0xe9,1,0xeb,2,0xeb,0xf7,0xcc};
// Same arithmetic on an actual path with a forward jump in every lap.
constexpr uint8_t control[]{0xeb,2,0x90,0x90,0x01,0xd6,0x83,0xe9,1,0x75,0xf5,0xcc};
// ADD / JMP over padding, SUB / JNZ back to ADD, MOV on the exit path.
constexpr uint8_t paired[]{0x01,0xd6,0xeb,4,0x90,0x90,0x90,0x90,
                           0x83,0xe9,1,0x75,0xf3,0x89,0xf0,0xcc};
// TEST AL,AL retires with the checked owner, whereas LAHF needs a further handoff.
constexpr uint8_t mixed[]{0x8b,0x17,0x84,0xc0,0x01,0xd6,0x83,0xe9,1,0x75,0xf5,0xcc};
// Nine distinct MOV leaves before the arithmetic branch. The returning
// edge recurs every ten steps, outside the exact eight-step window.
constexpr uint8_t longer[]{0x8b,0x17,0x8b,0x17,0x8b,0x17,0x8b,0x17,0x8b,0x17,
                          0x8b,0x17,0x8b,0x17,0x8b,0x17,0x8b,0x17,
                          0x01,0xd6,0x83,0xe9,1,0x75,0xe7,0xcc};

void profile_boundaries() {
    cold::CycleProfile p(64,16);
    cold::CheckedProfile::Totals t;
    auto lap=[&] {
        p.native(1,2,cold::CycleProfile::read,1);
        p.attempt(2,2,0,7,t);
        p.attempt(2,3,1,11,t);
        p.scalar(3,1);
    };
    lap();
    p.boundary(true);
    lap();
    if (t.cycle_calls) throw std::runtime_error("cycle crossed external service");
    lap();
    if (t.cycle_calls!=2 || t.cycle_retired!=1 || t.cycle_ticks!=18)
        throw std::runtime_error("checked retry cost");
    p.boundary(false);
    for (unsigned j=0;j<4;++j) {
        for (unsigned i=1;i<=8;++i) p.native(i,i+1,0,1);
        p.attempt(9,1,1,11,t);
    }
    if (t.cycle_calls!=2) throw std::runtime_error("cycle exceeded depth bound");
}

void direct_cuts() {
    FexMemory mem;
    auto* text=mem.map(code,4096,5);
    std::copy_n(paired,sizeof(paired),text);
    cold::Compiler c;
    uint64_t regs[16]{0,1,3};
    arm_native::Bank bank{regs,nullptr,nullptr,code,2,0,2,0,false};
    uint8_t cancel{};
    auto run=[&](unsigned left, uint64_t offset) {
        bank.left=left;
        if (c.run(mem,bank,0,0,cancel) || bank.pc!=code+offset || bank.left!=(cancel?left:0))
            throw std::runtime_error("direct edge boundary");
    };
    run(2,8); // An owner exit after A cannot complete a pair with a later B.
    cancel=1;
    run(2,8);
    cancel=0;
    run(2,13);
    bank.pc=code;
    regs[1]=1;
    run(3,11); // A followed by only the SUB, single-step B.
    c.checked_snapshot(4,[](uint64_t n){return n;},false);

    using C=cold::CycleProfile;
    C p(2,16);
    cold::CheckedProfile::Totals form;
    auto a=[&]{ p.native(16,64,C::branch,2,0,true,{20,64}); };
    auto b=[&]{ p.native(64,70,0,1,0,true,{70}); };
    a(); p.attempt(64,64,0,0,form); b();
    a(); p.attempt(64,64,1,0,form); b();
    a(); p.incomplete(); b();
    a(); p.scalar(64,64); b();
    a(); p.boundary(true); b();
    a(); p.owner_start(); b();
    p.report(5,[](uint64_t n){return n;},false);
    // Two distinct keys with the same slot. Neither can inherit a visit.
    a(); b();
    p.native(18,65,C::branch,2,0,true,{22,65});
    p.native(65,70,0,1,0,true,{70});
    a(); b();
    p.report(6,[](uint64_t n){return n;},false);
}

void straight_groups() {
    FexMemory mem;
    auto* text=mem.map(code,4096,5);
    auto* ram=mem.map(data,8192,6);
    auto* target=mem.map(data+16384,4096,6); // Same grant slot, different allocation.
    constexpr uint8_t mix[]{
        0x8b,7,0xc5,0xf8,0x28,0x17, // MOV EAX,[RDI] / VMOVAPS XMM2,[RDI]
        0xc5,0xfa,0x11,0x57,8,0x89,0x47,24, // VMOVSS [RDI+8],XMM2 / MOV [RDI+24],EAX
        0xc5,0xf8,0x57,0xc0,0x01,0xc2,0xcc}; // VXORPS / ADD EDX,EAX
    constexpr uint8_t streams[]{0x8b,7,0x89,6,0x8b,7,0x89,6,0xcc};
    constexpr uint8_t pointer[]{0x48,0x8b,0x47,32,0x8b,0x10,0x89,0x57,16,0xcc};
    std::copy_n(mix,sizeof(mix),text);
    std::copy_n(streams,sizeof(streams),text+64);
    std::copy_n(pointer,sizeof(pointer),text+128);
    std::array<uint64_t,16> regs{};
    std::array<uint8_t,256> lo{},hi{};
    cold::Compiler c;
    uint8_t cancel{};
    auto run=[&](unsigned frame,unsigned offset,unsigned size,unsigned count) {
        regs[7]=data;
        regs[6]=data+16384;
        arm_native::Bank bank{regs.data(),lo.data(),hi.data(),code+offset,32,0,2,0,false};
        if (c.run(mem,bank,0,0,cancel) || bank.pc!=code+offset+size-1 || bank.left!=32-count)
            throw std::runtime_error("straight group boundary");
        c.checked_snapshot(frame,[](uint64_t n){return n;},false);
    };
    ram[0]=17;
    run(1,0,sizeof(mix),6);
    // Narrow the read to a read-only grant without touching the target bytes.
    mem.fence_gpu_pages(std::array{GpuWriteRange{data+4096,1}});
    run(2,0,sizeof(mix),6);
    if (ram[8]!=17 || ram[24]!=17 || regs[2]!=34) throw std::runtime_error("mixed access");
    mem.release_gpu_pages();
    run(3,64,sizeof(streams),4);
    if (target[0]!=17) throw std::runtime_error("separate allocations");
    const uint64_t next=data+64;
    std::memcpy(ram+32,&next,8);
    ram[64]=31;
    run(4,128,sizeof(pointer),3);
    if (ram[16]!=31) throw std::runtime_error("dependent address");

    using C=cold::CycleProfile;
    C p(64,16);
    cold::CheckedProfile::Totals form;
    unsigned pc=1;
    auto leaf=[&](unsigned n=1, unsigned traits=0){
        p.native(pc,pc+n,traits,n,0,true,{pc+n});
        pc+=n;
    };
    leaf(9); leaf(8); leaf(8); // 9+8 crosses the instruction cap. 8+8 fits.
    p.owner_start(1);
    for (unsigned i=0;i<9;++i) leaf();
    p.owner_start(2);
    leaf(); p.attempt(pc,pc,0,0,form);
    leaf(); p.incomplete();
    leaf(); p.boundary(true);
    leaf(); leaf(1,C::split); leaf(); leaf(1,C::transfer); leaf();
    p.report(5,[](uint64_t n){return n;},false);
}

struct Guest {
    Engine& cpu;
    unsigned thread;
    explicit Guest(Engine& cpu) : cpu(cpu) {
        cpu.map(code,4096,5);
        cpu.map(data,16384,6);
        cpu.write(data,std::array<uint8_t,4>{3});
        thread=cpu.create({.rip=code});
    }
    auto run(std::span<const uint8_t> image, unsigned rounds, bool load, uint64_t* elapsed=nullptr) {
        if (load) cpu.write(code,image); // Same address, new executable generation.
        cpu.reset_thread(thread,{.rip=code,.rdi=data,.rdx=3,.rcx=rounds});
        const bool spin=image.data()==flags;
        const auto start=elapsed?clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID):0;
        auto e=cpu.run(thread,spin?258:elapsed?16*rounds:2048,forever);
        if (elapsed) *elapsed=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-start;
        if (spin) {
            if (e.reason!=Reason::budget || e.state.rip!=code+3 || e.state.rcx!=1)
                throw std::runtime_error("live flag budget");
        } else if (e.reason!=Reason::service || e.trap_pc!=code+image.size()-1 ||
                   e.state.rsi!=3*rounds || e.state.rcx)
            throw std::runtime_error("arithmetic cycle");
        return std::bit_cast<std::array<uint64_t,12>>(e.state);
    }
};
}

int main(int argc, char** argv) try {
    profile_boundaries();
    if (argc==2 && std::string_view(argv[1])=="--linear") {
        using C=cold::CycleProfile;
        C p(64,16);
        for (unsigned i=1;i<=9;++i) p.native(i,i+1,C::read,1);
        p.native(10,11,C::flags,2);
        p.native(11,12,C::branch,1);
        p.native(12,13,C::write,1);
        p.owner_start();
        p.native(13,14,C::vector,1);
        p.native(14,15,C::branch,1,0,false);
        p.native(15,16,0,1);
        p.native(20,21,0,1);
        p.native(21,22,C::branch,1,10);
        p.report(1,[](uint64_t n){ return n; },false);
        return 0;
    }
    Sink sink;
    if (argc>=2 && std::string_view(argv[1])=="--trace") cold::observer=&sink;
    if (argc==3 && std::string_view(argv[2])=="--groups") {
        straight_groups();
        cold::observer=nullptr;
        return 0;
    }
    auto oracle=unicorn(), candidate=fexcore();
    Guest a(*oracle), b(*candidate);
    if (argc==3 && std::string_view(argv[2])=="--edges") {
        for (unsigned frame=1;frame<=3;++frame) {
            const unsigned rounds=frame==1?69:3;
            if (a.run(paired,rounds,frame!=2)!=b.run(paired,rounds,frame!=2))
                throw std::runtime_error("direct edge state");
            candidate->profile_frame(frame);
        }
        direct_cuts();
        cold::observer=nullptr;
        return 0;
    }
    if (argc==3 && std::string_view(argv[2])=="--benchmark") {
        std::array<uint64_t,31> times{};
        b.run(longer,4096,true,&times[0]);
        for (auto& t:times) b.run(longer,4096,false,&t);
        candidate->profile_frame(1);
        std::sort(times.begin(),times.end());
        std::printf("iterations=4096 samples=31 median_cpu_ns=%llu p95_cpu_ns=%llu\n",times[15],times[29]);
        cold::observer=nullptr;
        return 0;
    }
    unsigned frame{};
    auto compare=[&](std::span<const uint8_t> image, unsigned rounds=257, bool load=true) {
        if (a.run(image,rounds,load)!=b.run(image,rounds,load))
            throw std::runtime_error("state mismatch");
        candidate->profile_frame(++frame);
    };
    compare(ram);
    compare(checked);
    compare(vector);
    compare(multi);
    compare(ja);
    compare(flags,2);
    compare(count,64);
    compare(count,2,false); // The 64th taken edge queues exactly one job.
    compare(address);
    for (unsigned i=0;i<65;++i) {
        if (a.run(acyclic,1,!i)!=b.run(acyclic,1,!i))
            throw std::runtime_error("non-cyclic jump state");
    }
    candidate->profile_frame(++frame);
    compare(control);
    compare(mixed);
    compare(longer,128);
    candidate->profile_frame(1821); // Normalized checked-form snapshot.
    cold::observer=nullptr;
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return std::string_view(e.what())=="unicorn_host_cache_unavailable"?77:1;
}
