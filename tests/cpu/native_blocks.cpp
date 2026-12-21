#include "ps5/cpu.hpp"
#include "../../src/cpu/hot_block_cache.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <vector>

using namespace ps5::cpu;
namespace ps5::cpu {
unsigned translated_span_edges_for_test(const Engine&);
unsigned translated_memory_guards_for_test(const Engine&);
}
using Clock = std::chrono::steady_clock;
constexpr uint64_t code = 0x100000, data = 0x200000;
using Bytes = std::vector<uint8_t>;

struct Result {
    Reason reason;
    std::array<uint64_t,12> regs;
    std::optional<uint64_t> fault;
    std::array<uint8_t,8192> memory;
    bool operator==(const Result&) const = default;
};

struct Machine {
    std::unique_ptr<Engine> cpu = unicorn();
    explicit Machine(bool fast, bool guard) {
        cpu->map(code,4096,1);
        cpu->map(data,8192,6);
        if (guard) enable_native_instruction_guard(*cpu);
        if (fast) enable_native_blocks(*cpu);
    }
    unsigned prepare(const Bytes& program, uint64_t count, uint64_t dst) {
        if (!program.empty()) cpu->write(code,program);
        std::array<uint8_t,8192> seed{};
        for (unsigned i=0; i<seed.size(); ++i) seed[i] = uint8_t(i*13+17);
        cpu->write(data,seed);
        return cpu->create({.rip=code,.rsp=data+8000,.rax=0x123456789ULL,.rdi=dst,
                            .rsi=data,.rdx=0xfeedface12345678ULL,.rcx=count});
    }
    Result step(unsigned thread, unsigned budget, uint64_t stop=0) {
        auto e=cpu->run(thread,budget,Clock::now()+std::chrono::seconds(5),stop);
        Result r{e.reason,std::bit_cast<std::array<uint64_t,12>>(e.state),e.fault_address,{}};
        cpu->read(data,r.memory);
        return r;
    }
};

const Bytes arithmetic{0x01,0xd0,0x31,0xc2,0x83,0xe9,1,0x75,0xf7,0x9c,0x5f,0xcc};
// ADD RAX,-3 / DEC RCX and ADD R8,RAX / XOR EAX,R8D / SUB RCX,1.
const Bytes decrement{0x48,0x83,0xc0,0xfd,0x48,0xff,0xc9,0x75,0xf7,0x9c,0x5f,0xcc};
const Bytes mixed{0x4c,0x03,0xc0,0x44,0x31,0xc0,0x48,0x83,0xe9,1,0x75,0xf4,0x9c,0x5f,0xcc};
const Bytes copy{0xf3,0xa4,0xcc}, fill{0xf3,0xaa,0xcc};

void profile_policy() {
    struct Probe {
        uint64_t pc{};
        unsigned visits{}, length{}, count{};
        std::array<uint8_t, 4> text{};
        bool decode() {
            ++count; // Even failed decoders may have emitted partial operations.
            ++calls();
            return text[0] != 0;
        }
        static unsigned& calls() { static unsigned n{}; return n; }
    };
    native_blocks::HotBlockCache<Probe,1,2> cache;
    const Bytes valid{1}, invalid{0}, longer{1,2};
    auto expect = [&](unsigned pc, const Bytes& bytes, bool hot, unsigned calls) {
        const auto* b = cache.lookup(pc,bytes);
        if (bool(b)!=hot || Probe::calls()!=calls || (b && b->count!=1))
            throw std::runtime_error("unexpected block admission or re-decode");
    };
    expect(0,valid,false,0);
    expect(1,valid,false,0);
    expect(0,valid,true,1);
    expect(1,valid,true,2);
    expect(0,valid,true,2);
    expect(2,invalid,false,2);
    expect(2,invalid,false,3);
    expect(2,invalid,false,3);
    expect(3,valid,false,3);
    expect(0,valid,true,3);
    expect(0,invalid,false,3);
    expect(0,invalid,false,4);
    expect(0,valid,false,4);
    expect(0,valid,true,5);
    expect(0,longer,false,5);
    expect(0,longer,true,6);
    decltype(cache) independent;
    if (independent.lookup(0,longer)) throw std::runtime_error("shared block profile");
}

// Branch offsets 7 and 134 collide in the original direct-mapped table.
// Each invocation is too short to batch until a prior visit has trained it.
constexpr unsigned alias_offset = 127;
Bytes aliases() {
    Bytes program = arithmetic;
    program.resize(alias_offset,0x90);
    program.insert(program.end(),arithmetic.begin(),arithmetic.end());
    return program;
}

void warm_loops() {
    Machine ref(false,true), fast(true,true);
    const auto program = aliases();
    auto run = [&](unsigned offset, unsigned budget, bool accelerated) {
        auto a=ref.cpu->create({.rip=code+offset,.rsp=data+8000,.rax=123,.rdx=456,.rcx=10});
        auto b=fast.cpu->create({.rip=code+offset,.rsp=data+8000,.rax=123,.rdx=456,.rcx=10});
        auto before=native_block_stats(*fast.cpu).iterations;
        if (ref.step(a,budget)!=fast.step(b,budget) ||
            (native_block_stats(*fast.cpu).iterations>before)!=accelerated)
            throw std::runtime_error("unexpected warm loop behavior");
    };
    ref.cpu->write(code,program);
    fast.cpu->write(code,program);
    run(0,100,false);
    run(alias_offset,100,false);
    run(0,16,false);
    run(0,100,true);
    run(alias_offset,100,true);
    auto changed=arithmetic;
    changed[0]=0x29;
    ref.cpu->write(code,changed);
    fast.cpu->write(code,changed);
    run(0,100,false);
    run(0,100,true);
}

void decision_cache() {
    Machine m(true,false);
    const Bytes add{0x83,0xc0,1,0xcc};
    auto run = [&](unsigned id, uint64_t expect, uint64_t hits) {
        auto r=m.step(id,10);
        if (r.reason!=Reason::service || r.regs[3]!=expect ||
            native_block_stats(*m.cpu).plain_hits!=hits)
            throw std::runtime_error("stale instruction decision");
    };
    auto next = [&]{return m.cpu->create({.rip=code,.rax=2});};
    run(m.prepare(add,1,data),0x2345678a,0);
    run(next(),3,0); // First cached classification after cold text acquisition.
    run(next(),3,1);
    auto id=next();
    if (m.step(id,10,code).reason!=Reason::stopped) throw std::runtime_error("cached checkpoint");
    run(id,3,2);
    m.cpu->write(code,Bytes{0x83,0xe8,1,0xcc});
    run(next(),1,2);
    run(next(),1,2);
    run(next(),1,3);
    if (m.step(next(),10,code+100).reason!=Reason::service ||
        native_block_stats(*m.cpu).plain_hits!=4)
        throw std::runtime_error("distant checkpoint prevented cache reuse");
    if (m.step(next(),10,code+3).reason!=Reason::stopped ||
        native_block_stats(*m.cpu).plain_hits!=4)
        throw std::runtime_error("near checkpoint was cached");
}

void register_span_service() {
    // Exercise a long register span ending in a service with a stop at
    // every boundary, then resume from the same materialized state.
    Bytes program;
    for (unsigned i = 0; i < 32; ++i)
        program.insert(program.end(), {0x01,0xd0,0x31,0xc2});
    program.push_back(0xcc);
    Machine ref(false,false), checked(true,true);
    ref.cpu->write(code,program);
    checked.cpu->write(code,program);
    for (unsigned i = 0; i <= 64; ++i) {
        auto a = ref.prepare({},1,data), b = checked.prepare({},1,data);
        ref.cpu->set_service_stop(a,code + 2*i);
        checked.cpu->set_service_stop(b,code + 2*i);
        auto x = ref.step(a,1025+i), y = checked.step(b,1025+i);
        if (x != y || x.reason != Reason::stopped)
            throw std::runtime_error("register span stop diverged");
        ref.cpu->set_service_stop(a,0);
        checked.cpu->set_service_stop(b,0);
        x = ref.step(a,65-i);
        y = checked.step(b,65-i);
        if (x != y || x.reason != Reason::service)
            throw std::runtime_error("register span service diverged");
    }
}

void immediate_span_boundaries() {
    // Fresh engine, single straight-line block. Only the extended register
    // forms can generate span edges, and the warm run traverses all of them.
    const Bytes program{
        0x48,0x83,0xc0,0xff,             // add rax,-1
        0x48,0x8d,0x4c,0x50,0x20,        // lea rcx,[rax+rdx*2+32]
        0x48,0x81,0xf1,1,2,3,4,          // xor rcx,imm32
        0x48,0x8d,0x15,4,0,0,0,          // lea rdx,[rip+4]
        0x48,0x35,1,2,3,4,               // xor rax,imm32
        0x41,0xb8,1,2,3,4,               // mov r8d,imm32
        0x49,0xb9,1,2,3,4,5,6,7,8,       // mov r9,imm64
        0x48,0xc7,0xc6,0xff,0xff,0xff,0xff, // mov rsi,-1
        0x48,0xf7,0xc1,1,2,3,4,          // test rcx,imm32
        0x9c,0x5f,0xcc,                  // pushfq; pop rdi; int3
    };
    Machine ref(false,false), checked(true,true);
    auto a = ref.prepare(program,1,data), b = checked.prepare(program,1,data);
    const auto warm = checked.step(b,512);
    if (warm != ref.step(a,512) || warm.reason != Reason::service)
        throw std::runtime_error("immediate span warm run");
    const auto* spans = std::getenv("PS5_FEX_TCG_SPANS");
    if (spans && std::string_view(spans) == "1" && !translated_span_edges_for_test(*checked.cpu))
        throw std::runtime_error("no immediate span was emitted");

    unsigned index = 0;
    for (unsigned offset : {0,4,9,16,23,29,35,45,52,59,60,61}) {
        for (unsigned mode = 0; mode < 4; ++mode) {
            a = ref.prepare({},1,data);
            b = checked.prepare({},1,data);
            if (mode == 0) {
                ref.cpu->set_service_stop(a,code+offset);
                checked.cpu->set_service_stop(b,code+offset);
            }
            const auto stop = mode == 1 ? code+offset : 0;
            const auto budget = mode == 2 ? index : mode == 3 ? 1025+index : 512;
            auto x = ref.step(a,budget,stop), y = checked.step(b,budget,stop);
            const auto expected = mode < 2 ? Reason::stopped : mode == 2 ? Reason::budget : Reason::service;
            if (x != y || x.reason != expected || (mode != 3 && x.regs[0] != code+offset))
                throw std::runtime_error("immediate span boundary");
            if (mode == 3) continue;
            ref.cpu->set_service_stop(a,0);
            checked.cpu->set_service_stop(b,0);
            if (ref.step(a,512) != warm || checked.step(b,512) != warm)
                throw std::runtime_error("immediate span resume");
        }
        ++index;
    }
}

void memory_boundaries() {
    // The store feeds a pointer load, then a dependent RMW and reload.
    // Capture its flags after a store, and CMP flags after another load.
    const Bytes program{
        0x48,0x89,0x3e,      // mov [rsi],rdi
        0x48,0x8b,0x0e,      // mov rcx,[rsi]
        0x48,0x8b,0x01,      // mov rax,[rcx]
        0x48,0x01,0x11,      // add [rcx],rdx
        0x4c,0x8b,0x01,      // mov r8,[rcx]
        0x4c,0x89,0x46,0x08, // mov [rsi+8],r8
        0x9c,0x41,0x59,      // pushfq, pop r9
        0x48,0x3b,0x01,      // cmp rax,[rcx]
        0x48,0x8b,0x56,0x08, // mov rdx,[rsi+8]
        0x9c,0x5f,0xcc,      // pushfq, pop rdi, int3
    };
    Machine ref(false,false), checked(true,true);
    ref.cpu->write(code,program);
    checked.cpu->write(code,program);
    constexpr unsigned offsets[]{0,3,6,9,12,15,19,20,22,25,29,30,31};
    for (auto dst : {data+128, data+4093}) {
        const auto warm = ref.step(ref.prepare({},1,dst),512);
        if (warm.reason != Reason::service || warm != checked.step(checked.prepare({},1,dst),512))
            throw std::runtime_error("memory reuse warm run");
        if (!translated_memory_guards_for_test(*checked.cpu))
            throw std::runtime_error("no memory reuse guard emitted");
        for (unsigned i = 0; i < std::size(offsets); ++i) {
            const auto pc = code + offsets[i];
            for (unsigned mode = 0; mode < 4; ++mode) {
                auto a = ref.prepare({},1,dst), b = checked.prepare({},1,dst);
                if (mode == 0) {
                    ref.cpu->set_service_stop(a,pc);
                    checked.cpu->set_service_stop(b,pc);
                }
                const auto stop = mode == 1 ? pc : 0;
                const auto budget = mode == 2 ? i : mode == 3 ? 1025+i : 512;
                auto x = ref.step(a,budget,stop), y = checked.step(b,budget,stop);
                if (mode < 3) {
                    if (x != y || x.regs[0] != pc || x.reason != (mode == 2 ? Reason::budget : Reason::stopped))
                        throw std::runtime_error("memory reuse boundary");
                    ref.cpu->set_service_stop(a,0);
                    checked.cpu->set_service_stop(b,0);
                    x = ref.step(a,512);
                    y = checked.step(b,512);
                }
                if (x != warm || y != warm) throw std::runtime_error("memory reuse flags or resume");
            }
        }
    }
    // Fault after a committed prefix. Compare even partially written bytes
    // at the end of a mapping with unguarded Unicorn.
    for (uint8_t opcode : {0x8b,0x89}) {
        const Bytes fault{0x48,0x89,0x3e,0x48,0x8b,0x0e,0x48,opcode,0x01,0xcc};
        for (auto dst : {data+8189, data+8192, code}) {
            const auto x = ref.step(ref.prepare(fault,1,dst),1027);
            const auto y = checked.step(checked.prepare(fault,1,dst),1027);
            if (x != y || x.reason != Reason::fault || !x.fault || x.regs[0] != code+6)
                throw std::runtime_error("memory reuse fault");
        }
    }
}

void register_boundaries() {
    immediate_span_boundaries();
    register_span_service();
    // Chain dependent register operations, observe flags and fault after
    // materializing the result. Force a deadline poll on each successive op.
    const Bytes program{0x01,0xd0, 0x48,0x89,0xc1, 0x31,0xca, 0x48,0x29,0xd1,
                        0x39,0xca, 0x9c,0x5f, 0x48,0x8b,0x00};
    Machine ref(false,false), checked(true,true);
    // Keep the same translated block as checkpoint and budget change.
    ref.cpu->write(code,program);
    checked.cpu->write(code,program);
    unsigned index = 0;
    for (unsigned offset : {0,2,5,7,10,12,13,14}) {
        ++index;
        for (unsigned budget : {index,1024+index,2000u}) {
            auto a = ref.prepare({},1,data), b = checked.prepare({},1,data);
            const auto stop = budget == 2000 ? code+offset : 0;
            auto x = ref.step(a,budget,stop), y = checked.step(b,budget,stop);
            if (x != y) throw std::runtime_error("register boundary diverged");
            if (x.reason != Reason::fault) {
                x = ref.step(a,100);
                y = checked.step(b,100);
            }
            if (x != y || x.reason != Reason::fault || !x.fault)
                throw std::runtime_error("resumed register state diverged");
        }
    }
}

void controls(bool guard) {
    Machine ref(false,guard), fast(true,guard);
    auto compare = [&](const Bytes& prog,unsigned count,uint64_t dest,unsigned budget,
                       uint64_t stop=0, bool fault=false) {
        auto a=ref.prepare(prog,count,dest), b=fast.prepare(prog,count,dest);
        for (unsigned pass=0; pass<3; ++pass) {
            auto x=ref.step(a,budget,stop), y=fast.step(b,budget,stop);
            if (!(x==y)) {
                std::fprintf(stderr,"op=%x count=%u pass=%u budget=%u rip=%llx/%llx rcx=%llu/%llu\n",
                             prog[0],count,pass,budget,x.regs[0],y.regs[0],x.regs[8],y.regs[8]);
                throw std::runtime_error("native execution diverged");
            }
            if (x.reason==Reason::service || (fault && x.reason==Reason::fault)) {
                if (fault != (x.reason==Reason::fault)) throw std::runtime_error("unexpected termination");
                return;
            }
            if (x.reason!=Reason::budget && x.reason!=Reason::stopped)
                throw std::runtime_error("unexpected stop");
            stop=0;
            budget=50000;
        }
        throw std::runtime_error("did not complete");
    };
    for (unsigned budget : {1,29,98,1023,1024,1025,4097,30000}) {
        compare(arithmetic,4096,data+4096,budget);
        compare(decrement,4096,data+4096,budget);
        compare(mixed,4096,data+4096,budget);
        compare(copy,4096,data+4096,budget);
        compare(fill,4096,data+4096,budget);
    }
    auto before=native_block_stats(*fast.cpu);
    if (!before.iterations || !before.bytes) throw std::runtime_error("accelerator never used");
    // Same PC and length, changed register operations.
    for (uint8_t op : {0x09,0x21,0x29,0x89,0x31}) {
        auto program=arithmetic;
        program[0]=op;
        compare(program,1111,data+4096,1057);
    }
    // Vary the counter register and operands, including a read of the
    // counter before decrement, and verify the live register results.
    compare({0x01,0xc8,0x31,0xc2,0x83,0xe9,1,0x75,0xf7,0xcc},3000,data+4096,1067);
    compare({0x89,0xca,0x01,0xd0,0x83,0xea,1,0x75,0xf9,0xcc},3000,data+4096,2009);
    compare(arithmetic,500,data+4096,30000,code+2);
    // Resume with newly installed stops inside an already hot block.
    for (bool service : {false,true}) {
        auto a=ref.prepare(arithmetic,3000,data+4096), b=fast.prepare(arithmetic,3000,data+4096);
        if (ref.step(a,1023)!=fast.step(b,1023)) throw std::runtime_error("pre-stop mismatch");
        if (service) {
            ref.cpu->set_service_stop(a,code+2);
            fast.cpu->set_service_stop(b,code+2);
        }
        const auto x=ref.step(a,10000,service ? 0 : code+2);
        const auto y=fast.step(b,10000,service ? 0 : code+2);
        if (x!=y || x.regs[0]!=code+2) throw std::runtime_error("missed interior stop");
    }
    // Replace the continuation at a budget stop with PUSHFQ, POP RDI,
    // INT3 to compare the arithmetic flags left by the skipped iterations.
    for (const auto& program : {arithmetic,decrement,mixed}) {
        for (unsigned budget : {99,100,103,999,1023,2039,4003}) {
            auto a=ref.prepare(program,3000,data+4096), b=fast.prepare(program,3000,data+4096);
            auto x=ref.step(a,budget), y=fast.step(b,budget);
            if (x!=y || x.reason!=Reason::budget) throw std::runtime_error("flag stop mismatch");
            const Bytes capture{0x9c,0x5f,0xcc};
            ref.cpu->write(x.regs[0],capture);
            fast.cpu->write(x.regs[0],capture);
            if (ref.step(a,10)!=fast.step(b,10)) throw std::runtime_error("flag mismatch");
        }
    }
    // Cross the low-word wrap without running the full 64-bit trip count.
    {
        const auto prior=native_block_stats(*fast.cpu).iterations;
        auto a=ref.prepare(decrement,0x100000040ULL,data);
        auto b=fast.prepare(decrement,0x100000040ULL,data);
        auto x=ref.step(a,300), y=fast.step(b,300);
        if (x!=y || x.reason!=Reason::budget || native_block_stats(*fast.cpu).iterations==prior)
            throw std::runtime_error("wide counter mismatch");
    }
    // Require the intended path per case, even when both engines agree.
    enum class Path { scalar, loop, rep };
    auto check = [&](Path path, const Bytes& prog, unsigned count, uint64_t dst,
                     unsigned budget=30000, bool fault=false) {
        const auto prior=native_block_stats(*fast.cpu);
        compare(prog,count,dst,budget,0,fault);
        const auto after=native_block_stats(*fast.cpu);
        if ((after.iterations!=prior.iterations)!=(path==Path::loop) ||
            (after.bytes!=prior.bytes)!=(path==Path::rep)) {
            std::fprintf(stderr,"path mismatch op=%x %x count=%u guard=%d\n",prog[0],prog[1],count,guard);
            throw std::runtime_error("unexpected native block path");
        }
    };
    // EAX and EBX counters. Copy the final EBX into visible EDI.
    check(Path::loop,{0x89,0xc8,0x01,0xc2,0x83,0xe8,1,0x75,0xf9,0xcc},321,data);
    check(Path::loop,{0x89,0xcb,0x31,0xd8,0x83,0xeb,1,0x75,0xf9,0x89,0xdf,0xcc},321,data);
    // Two-byte register operation and DEC ecx have a four-byte body.
    check(Path::loop,{0x01,0xd0,0xff,0xc9,0x75,0xfa,0x9c,0x5f,0xcc},321,data);
    check(Path::loop,decrement,4096,data);
    check(Path::loop,mixed,4096,data);
    // R9D counter read in the body, DEC after MOV preserving STC.
    check(Path::loop,{0x41,0x89,0xc9,0xf9,0x41,0x8b,0xc1,0x41,0xff,0xc9,
                      0x75,0xf8,0x9c,0x5f,0xcc},321,data);
    // A self-add is not invariant. Reverse SUB reads the changing counter.
    check(Path::loop,{0x01,0xc0,0x83,0xe9,1,0x75,0xf9,0xcc},321,data);
    check(Path::loop,{0x48,0x2b,0xc1,0x83,0xe9,1,0x75,0xf8,0xcc},321,data);
    for (uint8_t modrm : {0xc0,0xc8,0xe0,0xe8,0xf0})
        check(Path::loop,{0x83,modrm,0x81,0xff,0xc9,0x75,0xf9,0x9c,0x5f,0xcc},321,data);
    // ADC, a memory source, and a counter write via the reverse direction.
    check(Path::scalar,{0x83,0xd0,1,0xff,0xc9,0x75,0xf9,0xcc},321,data);
    check(Path::scalar,{0x48,0x03,0x06,0xff,0xc9,0x75,0xf9,0xcc},321,data);
    check(Path::scalar,{0x48,0x8b,0xc9,0xff,0xc9,0x75,0xf9,0xcc},321,data);
    // Same legal body with a near JNZ, then a counter write and unsupported opcodes.
    check(Path::scalar,{0x01,0xd0,0x83,0xe9,1,0x0f,0x85,0xf5,0xff,0xff,0xff,0xcc},321,data);
    check(Path::scalar,{0x89,0xc9,0x83,0xe9,1,0x75,0xf9,0xcc},321,data);
    check(Path::scalar,{0x90,0x90,0x83,0xe9,1,0x75,0xf9,0xcc},321,data+4096,2000);
    // Exactly at the chunk threshold and mapping end. Forward overlap is
    // safe when the destination precedes the source, hazardous in reverse.
    check(Path::rep,fill,17,data+8192-17);
    check(Path::scalar,fill,16,data+8192-16);
    check(Path::rep,{0x48,0x83,0xc6,3,0xf3,0xa4,0xcc},250,data);
    check(Path::scalar,copy,250,data+3);
    check(Path::scalar,copy,0,data+4096,10);
    check(Path::scalar,fill,500,data+8190,1000,true);
    // Batch a valid prefix before the next poll, then fault at the mapping end.
    check(Path::rep,fill,500,data+8192-350,30000,true);
    check(Path::scalar,{0x48,0x81,0xc6,0xf0,0x1f,0,0,0xf3,0xa4,0xcc},64,data,1000,true);
    check(Path::scalar,{0xfd,0xf3,0xaa,0xfc,0xcc},64,data+4096,500);
}

void bench(const char* name, const Bytes& program, unsigned count, bool fast, unsigned alternate=0) {
    Machine m(fast,true);
    auto id=m.prepare(program,count,data+4096);
    std::vector<long long> ns;
    for (int i=0; i<111; ++i) {
        if (i) id=m.cpu->create({.rip=code+(i%2 ? alternate : 0),.rsp=data+8000,.rax=123,.rdi=data+4096,
                                  .rsi=data,.rdx=456,.rcx=count});
        auto start=Clock::now();
        auto e=m.cpu->run(id,50000,start+std::chrono::seconds(2));
        auto spent=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count();
        if (e.reason!=Reason::service) throw std::runtime_error("benchmark incomplete");
        if (i>=10) ns.push_back(spent);
    }
    std::sort(ns.begin(),ns.end());
    std::printf("%s fast=%d median_ns=%lld p95_ns=%lld\n",name,fast,ns[50],ns[95]);
}

int main(int argc,char** argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--memory-reuse") {
        memory_boundaries();
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--register-reuse") register_boundaries();
    profile_policy();
    warm_loops();
    decision_cache();
    controls(false);
    controls(true);
    if (argc==2 && std::string_view(argv[1])=="--benchmark")
        for (bool fast : {false,true}) {
            bench("aliases",aliases(),10,fast,alias_offset);
            bench("registers",arithmetic,4096,fast);
            bench("add-dec",decrement,4096,fast);
            bench("mixed",mixed,4096,fast);
            bench("movsb",copy,4096,fast);
            bench("stosb",fill,4096,fast);
        }
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what())=="unicorn_host_cache_unavailable") return 77;
    throw;
}
