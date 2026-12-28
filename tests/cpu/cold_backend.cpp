// Synthetic code only. No input bytes, paths or compilation parameters from argv.
#include "cpu/guest_integer.hpp"
#include "ps5/cpu.hpp"
#include <unicorn/unicorn.h>
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/sysctl.h>

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string_view>
#include <vector>

namespace {
using namespace ps5::cpu;
using Bytes = std::vector<uint8_t>;
constexpr uint64_t base = 0x180000, data = 0x500000, hole = data+4096;
constexpr unsigned blocks = 8192, rounds = 8192;
constexpr uint64_t stride = blocks*16;
constexpr auto unlimited = std::chrono::steady_clock::time_point::max();
uint64_t now() { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); }
void check(bool ok, const char* reason) { if (!ok) throw std::runtime_error(reason); }

struct Case {
    Bytes bytes;
    unsigned boundary; // service or designated unsupported instruction
    uint64_t eax = 0xffffffff, edi = 1, rsi = data+16, count = 1;
};
auto fixtures() {
    // Same startup shape as arm_warm.cpp, including the last INT3.
    Bytes chain(stride, 0xcc);
    for (unsigned i=0; i<blocks; ++i) {
        auto* b = chain.data() + i*16;
        b[0] = 0xb8; std::memcpy(b+1, &i, 4); // MOV EAX,i
        b[5] = 1; b[6] = 0xf8;                // ADD EAX,EDI
        if (i+1 < blocks) { b[7] = 0xeb; b[8] = 7; }
    }
    const Bytes loop{1,0xf8,0x83,0xe9,1,0x75,0xf9,0xcc}; // ADD, SUB ECX,1, JNZ
    const Bytes copy{0x8b,7,0x89,6,0xcc};               // MOV EAX,[RDI], MOV [RSI],EAX
    return std::array<Case,9>{{
        {std::move(chain), stride-9, 0, 12},
        {loop,7,0xffffffff,1,data+16,rounds}, {loop,7},
        {{1,0xf8,0xcc},2,0x7fffffff},                  // signed overflow
        {{1,0xf8,0x9f,0xcc},2},                        // carry, stop before LAHF
        {copy,4,7,data}, {copy,4,7,hole}, {copy,4,7,data,hole},
        // MOVDQU XMM0,[RDI], PADDD XMM0,XMM0, MOVDQU [RSI],XMM0
        {{0xf3,15,0x6f,7,0x66,15,0xfe,0xc0,0xf3,15,0x7f,6,0xcc},12,7,data}
    }};
}

struct State {
    uint64_t r[16]{}, xmm[2]{}, ram[4]{0x7fffffff80000000,0x11223344ffffffff,7,9};
    uint32_t flags = 2;
    explicit State(const Case& c) { r[0]=c.eax; r[1]=c.count; r[6]=c.rsi; r[7]=c.edi; }
    void report(unsigned i, uint64_t offset, char why, bool checked=false) const {
        for (unsigned j=2;j<16;++j)
            if (j!=6 && j!=7) check(!r[j],"unexpected GPR update");
        std::printf("state %u %llu %c %llu %llu %llu %llu %llu %llu %llu %llu %llu",
                    i, offset, why, r[0],r[1],r[6],r[7],ram[0],ram[1],ram[2],ram[3],xmm[0]);
        if (!checked) std::printf(" %llu %u",xmm[1],flags&0x8d7);
        std::putchar('\n');
    }
};
char boundary(const Case& c) { return c.bytes[c.boundary] == 0xcc ? 'S' : 'U'; }

// Decode only the closed corpus. Both branches have exactly one legal target.
enum class Op { imm, add, sub, back, next, load, store, vector_load, twice, vector_store, exit };
struct Insn { Op op; uint32_t arg; };
auto decode(const Case& c) {
    std::vector<Insn> ops;
    ops.reserve(3*blocks);
    auto bytes = std::span<const uint8_t>(c.bytes);
    for (uint32_t p=0; p<bytes.size();) {
        auto is = [&](std::initializer_list<uint8_t> seq) {
            return seq.size() <= bytes.size()-p && std::equal(seq.begin(),seq.end(),bytes.begin()+p);
        };
        auto take = [&](Op op, unsigned n, uint32_t arg=0) { ops.push_back({op,arg}); p+=n; };
        if (is({0xcc}) || is({0x9f})) {
            take(Op::exit,1,p | (uint32_t(is({0xcc})?'S':'U')<<24));
            return ops;
        }
        if (is({0xb8}) && bytes.size()-p >= 5) {
            uint32_t n;
            std::memcpy(&n,bytes.data()+p+1,4);
            check(n < blocks,"immediate out of range");
            take(Op::imm,5,n);
        } else if (is({1,0xf8})) take(Op::add,2);
        else if (is({0x83,0xe9,1})) take(Op::sub,3);
        else if (p == 5 && is({0x75,0xf9}) && c.count && c.count <= rounds &&
                 ops.size()==2 && ops[0].op==Op::add && ops[1].op==Op::sub) take(Op::back,2);
        else if (is({0xeb,7})) take(Op::next,9);
        else if (is({0x8b,7})) take(Op::load,2,p);
        else if (is({0x89,6})) take(Op::store,2,p);
        else if (is({0xf3,15,0x6f,7})) take(Op::vector_load,4,p);
        else if (is({0x66,15,0xfe,0xc0})) take(Op::twice,4);
        else if (is({0xf3,15,0x7f,6})) take(Op::vector_store,4,p);
        else throw std::runtime_error("unexpected synthetic instruction");
    }
    throw std::runtime_error("missing boundary");
}

// x0 = x86-order GPRs, x1/x2 = borrowed read/write spans or null,
// x3 = XMM0. Return the boundary kind and offset. A zero tag is a fault.
// These templates have no external address or unchecked indirect target.
using Piece = std::array<uint32_t,6>;
struct Plan {
    std::vector<Piece> pieces;
    Op flags = Op::exit;
    unsigned words{};
    void append(Piece part) {
        words += std::find(part.begin(),part.end(),0) - part.begin();
        pieces.push_back(part);
    }
};
Plan lower(const std::vector<Insn>& insns) {
    Plan plan;
    plan.pieces.reserve(insns.size());
    constexpr uint32_t ret = 0xd65f03c0;
    for (auto [op,arg] : insns) {
        const uint32_t pc = 0x52800000 | ((arg & 65535) << 5); // MOVZ W0,#offset
        switch (op) {
        case Op::imm: plan.append({0x52800008 | (arg<<5),0xf9000008}); break; // MOVZ, STR X8
        case Op::add: // LDR W8,[X0], LDR W9,[X0,#56], ADD W8,W8,W9, STR X8,[X0]
            plan.append({0xb9400008,0xb9403809,0x0b090108,0xf9000008});
            plan.flags = op;
            break;
        case Op::sub: // LDR W10,[X0,#8], SUBS W10,W10,#1, STR X10,[X0,#8]
            plan.append({0xb940080a,0x7100054a,0xf900040a});
            plan.flags = op;
            break;
        case Op::back: // B.NE entry
            check(plan.flags == Op::sub && plan.words < (1u<<18),"loop target");
            plan.append({0x54000001 | ((-plan.words & 0x7ffff)<<5)});
            break;
        case Op::next: plan.append({0x14000001}); break; // B next packed block
        case Op::load: // CBNZ X1,valid. Return at this PC on a missing grant.
            plan.append({0xb5000061,pc,ret,0xb9400028,0xf9000008}); break;
        case Op::store:
            plan.append({0xb5000062,pc,ret,0xb9400008,0xb9000048}); break;
        case Op::vector_load: // LDR Q0,[X1], STR Q0,[X3]
            plan.append({0xb5000061,pc,ret,0x3dc00020,0x3d800060}); break;
        case Op::twice: plan.append({0x4ea08400,0x3d800060}); break; // ADD V0.4S,V0.4S,V0.4S
        case Op::vector_store: plan.append({0xb5000062,pc,ret,0x3d800040}); break;
        case Op::exit: plan.append({pc,0x72a00000 | ((arg>>16)<<5),ret}); break;
        }
    }
    return plan;
}
auto emit(const Plan& plan) {
    std::vector<uint32_t> code;
    code.reserve(plan.words);
    for (auto& part : plan.pieces)
        for (auto word : part) {
            if (!word) break;
            code.push_back(word);
        }
    check(code.size()==plan.words,"emission size");
    return code;
}

class Slab {
    static constexpr size_t capacity = 256*1024;
    void* page;
public:
    Slab() {
        check(pthread_jit_write_protect_supported_np(),"JIT write protection unavailable");
        page = mmap(nullptr,capacity,PROT_READ|PROT_WRITE|PROT_EXEC,MAP_PRIVATE|MAP_ANON|MAP_JIT,-1,0);
        check(page!=MAP_FAILED,"MAP_JIT failed");
    }
    ~Slab() { munmap(page,capacity); }
    void publish(std::span<const uint32_t> code) {
        check(!code.empty() && code.size_bytes() <= capacity,"invalid publication extent");
        // Single owner, no live readers. No allocations or callbacks here.
        pthread_jit_write_protect_np(0);
        std::memcpy(page,code.data(),code.size_bytes());
        pthread_jit_write_protect_np(1);
        sys_icache_invalidate(page,code.size_bytes());
    }
    unsigned run(State& s, Op flags) const {
        using Entry = unsigned (*)(uint64_t*,const void*,void*,void*);
        unsigned offset = reinterpret_cast<Entry>(page)(s.r,s.r[7]==data?s.ram:nullptr,
                                                      s.r[6]==data+16?s.ram+2:nullptr,s.xmm);
        // Only the final definition escapes these straight paths. JNZ
        // consumes SUBS directly. Reconstruct the remaining flags once.
        if (flags == Op::add) integer::add(s.flags,s.r[0]-s.r[7],s.r[7],32);
        if (flags == Op::sub) integer::add(s.flags,s.r[1]+1,1,32,true);
        return offset;
    }
};

void native() {
    const auto cases = fixtures();
    const auto start = now();
    Slab slab;
    const auto ready = now();
    for (unsigned i=0; i<cases.size(); ++i) {
        const auto& c = cases[i];
        State s(c);
        auto ir = decode(c);
        const auto decoded = now();
        auto plan = lower(ir);
        const auto lowered = now();
        auto code = emit(plan);
        const auto emitted = now();
        slab.publish(code);
        const auto published = now();
        const auto result = slab.run(s,plan.flags);
        const auto offset = result & 0xffffff;
        auto done = now();
        if (!i)
            std::printf("setup_ns=%llu decode_ns=%llu lower_ns=%llu emit_ns=%llu publish_ns=%llu "
                        "first_ns=%llu total_ns=%llu bytes=%zu\n",ready-start,decoded-ready,lowered-decoded,
                        emitted-lowered,published-emitted,done-published,done-start,4*code.size());
        check(offset<=c.boundary,"invalid exit PC");
        s.report(i,offset,(result>>24)?char(result>>24):'F');
        if (i==1) {
            State repeat(c);
            auto t = now();
            auto end = slab.run(repeat,plan.flags);
            auto elapsed = now()-t;
            check(end==result && repeat.r[0]==s.r[0] && !repeat.r[1],"repeated branch work");
            std::printf("loop_ns=%llu\n",elapsed);
        }
    }
    for (auto bad : {Case{{0xb8,0xcc},1},Case{{0xeb,6,0xcc},2},Case{cases[1].bytes,7,0,1,data+16,0}}) {
        try { decode(bad); }
        catch (const std::runtime_error&) { continue; }
        throw std::runtime_error("invalid corpus admitted");
    }
}

// Unicorn is independent of both the ARM templates and the checked engine.
// Stop before INT3 or unsupported LAHF so EFLAGS and XMM0 are directly observable.
void reference() {
    // Same precondition as CheckedEngine. Unicorn can trap before uc_open returns.
    uint64_t line{};
    size_t length = sizeof(line);
    check(!sysctlbyname("hw.cachelinesize",&line,&length,nullptr,0) && line,
          "unicorn_host_cache_unavailable");
    auto ok = [](uc_err e) { check(e==UC_ERR_OK,uc_strerror(e)); };
    uc_engine* u{};
    ok(uc_open(UC_ARCH_X86,UC_MODE_64,&u));
    const auto cases = fixtures();
    ok(uc_mem_map(u,base,cases.size()*stride,5));
    ok(uc_mem_map(u,data,4096,3));
    constexpr int regs[]{UC_X86_REG_RAX,UC_X86_REG_RCX,UC_X86_REG_RSI,UC_X86_REG_RDI};
    constexpr unsigned ids[]{0,1,6,7};
    for (unsigned i=0; i<cases.size(); ++i) {
        const auto& c = cases[i];
        const auto pc = base+i*stride;
        State s(c);
        ok(uc_mem_write(u,pc,c.bytes.data(),c.bytes.size()));
        ok(uc_mem_write(u,data,s.ram,sizeof(s.ram)));
        for (unsigned j=0;j<4;++j) ok(uc_reg_write(u,regs[j],s.r+ids[j]));
        ok(uc_reg_write(u,UC_X86_REG_EFLAGS,&s.flags));
        ok(uc_reg_write(u,UC_X86_REG_XMM0,s.xmm));
        auto result = uc_emu_start(u,pc,pc+c.boundary,0,3*blocks+1);
        if (c.edi==hole) check(result==UC_ERR_READ_UNMAPPED,"missing reference read fault");
        else if (c.rsi==hole) check(result==UC_ERR_WRITE_UNMAPPED,"missing reference store fault");
        else ok(result);
        for (unsigned j=0;j<4;++j) ok(uc_reg_read(u,regs[j],s.r+ids[j]));
        ok(uc_reg_read(u,UC_X86_REG_EFLAGS,&s.flags));
        ok(uc_reg_read(u,UC_X86_REG_XMM0,s.xmm));
        ok(uc_mem_read(u,data,s.ram,sizeof(s.ram)));
        uint64_t rip;
        ok(uc_reg_read(u,UC_X86_REG_RIP,&rip));
        if (result==UC_ERR_OK) check(rip==pc+c.boundary,"oracle missed stop");
        s.report(i,rip-pc,result==UC_ERR_OK?boundary(c):'F');
    }
    ok(uc_close(u));
}

void checked() {
    const auto cases = fixtures();
    auto start = now();
    auto cpu = fexcore();
    cpu->map(base,stride,5);
    cpu->map(data,4096,6);
    cpu->write(base,cases[0].bytes);
    const auto id = cpu->create({.rip=base});
    check(!arm_native_active(*cpu),"generated owner in checked control");
    for (unsigned i=0; i<cases.size(); ++i) {
        const auto& c = cases[i];
        State s(c);
        const auto pc = base+i*stride;
        Registers seed{.rip=pc,.rax=c.eax,.rdi=c.edi,.rsi=c.rsi,.rcx=c.count};
        cpu->reset_thread(id,seed);
        cpu->write(data,std::bit_cast<std::array<uint8_t,32>>(s.ram));
        auto stop = boundary(c)=='U'?pc+c.boundary:0;
        auto t = now();
        auto e = cpu->run(id,3*blocks+1,unlimited,stop);
        auto done = now();
        if (!i) {
            std::printf("setup_ns=%llu first_inclusive_ns=%llu total_ns=%llu\n",t-start,done-t,done-start);
            cpu->profile_frame(1); // Cumulative checked codegen, inside the first run.
            cpu->map(base+stride,(cases.size()-1)*stride,5);
            for (unsigned j=1; j<cases.size(); ++j) cpu->write(base+j*stride,cases[j].bytes);
        }
        const bool fault = c.edi==hole || c.rsi==hole;
        check(e.reason==(fault?Reason::fault:stop?Reason::stopped:Reason::service),"checked exit");
        if (fault) check(e.fault_address==hole,"checked fault address");
        if (e.reason==Reason::service) check(e.state.rip==e.trap_pc+1,"service resume");
        s.r[0]=e.state.rax; s.r[1]=e.state.rcx; s.r[6]=e.state.rsi; s.r[7]=e.state.rdi;
        cpu->read(data,{reinterpret_cast<uint8_t*>(s.ram),sizeof(s.ram)});
        s.xmm[0]=std::bit_cast<uint64_t>(cpu->double_arg(id));
        s.report(i,(e.reason==Reason::service?e.trap_pc:e.state.rip)-pc,fault?'F':boundary(c),true);
        if (i==1) {
            cpu->reset_thread(id,seed);
            t = now();
            auto repeat = cpu->run(id,3*rounds+1,unlimited);
            const auto elapsed = now()-t;
            check(repeat.reason==Reason::service && repeat.trap_pc==e.trap_pc &&
                  repeat.state.rax==e.state.rax && !repeat.state.rcx,"checked loop");
            std::printf("loop_ns=%llu\n",elapsed);
        }
    }
}
}

int main(int argc,char** argv) try {
    check(argc==2,"expected native, checked or reference");
    std::string_view mode(argv[1]);
    if (mode=="native") native();
    else if (mode=="checked") checked();
    else if (mode=="reference") reference();
    else throw std::runtime_error("unknown synthetic mode");
} catch (const std::exception& e) {
    std::fprintf(stderr,"cold_backend %s\n",e.what());
    return std::string_view(e.what())=="unicorn_host_cache_unavailable" ? 77 : 1;
}
