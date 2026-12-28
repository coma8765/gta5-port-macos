#include "cold_compiler.hpp"
#include "cold_trace.hpp"
#include "fex_memory.hpp"
#include "fex_operand.hpp"
#include "guest_integer.hpp"
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sys/mman.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <unordered_map>

namespace ps5::cpu::cold {
namespace {
constexpr uint64_t limit = 1ull<<47;
constexpr unsigned max_insns = 16;
uint64_t now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Generated leaves only see the session GPRs, one freshly checked RAM grant
// (or a LEA value), and a private result. No host branches to guest values.
struct Result { uint64_t value, rhs; };
using Entry = void (*)(uint64_t*, uint64_t, Result*);
enum class Flags { none, add, sub, logic };
enum class Edge { fallthrough, branch, indirect, service };
struct Block {
    Entry entry{};
    uint64_t end{}, target{};
    FexOperand operand{};
    unsigned count{}, bits{}, condition{16};
    Flags flags{};
    Edge edge{};
};

// Only bytes of immutable executable pages, including a separately checked
// second page for a straddling instruction. All immediate fields are bounded.
struct Fetch {
    uint8_t tail[15];
    std::span<const uint8_t> at(FexMemory& mem, uint64_t pc) {
        if (!pc || pc>=limit) return {};
        const auto* p = mem.text(pc);
        if (!p) return {};
        const unsigned n = 4096 - pc%4096;
        if (n>=15) return {p,15};
        auto* next = pc+n<limit ? mem.text(pc+n) : nullptr;
        if (!next) return {p,n};
        std::memcpy(tail,p,n);
        std::memcpy(tail+n,next,15-n);
        return tail;
    }
};

// x0 = GPRs, x1 = operand, x2 = result, x8/x9/x10 = scratch.
// Each form emits at most 8 words. No code is visible until publication.
struct Builder {
    std::array<uint32_t,8*max_insns+1> code;
    unsigned used{};
    const char* why{"opcode"};
    void word(uint32_t value) { code.at(used++) = value; }
    void load(unsigned reg, unsigned dst, bool wide) {
        word((wide ? 0xf9400000 : 0xb9400000) | (reg << (wide?10:11)) | dst);
    }
    void store(unsigned reg, unsigned src) { word(0xf9000000 | (reg<<10) | src); }
    void literal(unsigned dst, uint64_t value) {
        word(0xd2800000 | ((value & 0xffff)<<5) | dst); // MOVZ
        for (unsigned i=1; (value>>=16)!=0; ++i)
            word(0xf2800000 | (i<<21) | ((value & 0xffff)<<5) | dst); // MOVK
    }

    unsigned instruction(Block& b, std::span<const uint8_t> s) {
        if (s.empty()) { why="fetch"; return 0; }
        if (s[0]==0xcc) {
            if (!b.count) b.edge=Edge::service;
            return 0;
        }
        const unsigned rex = (s[0]&0xf0)==0x40 ? s[0] : 0;
        unsigned i = !!rex;
        if (i==s.size()) { why="truncated"; return 0; }
        const auto op = s[i++];
        const bool wide = rex&8;
        const auto bits = wide ? 64u : 32u;
        auto immediate = [&](unsigned n) {
            uint64_t v{};
            std::memcpy(&v,s.data()+i,n);
            i+=n;
            return v;
        };
        if (op==0x90 && !rex) { word(0xd503201f); return i; }
        if (op>=0xb8 && op<=0xbf) {
            if (s.size()-i < bits/8) return 0;
            literal(8,immediate(bits/8));
            store((op&7) | ((rex&1)<<3),8);
            return i;
        }
        if (!rex && (op==0xeb || op==0xe9 || (op&0xf0)==0x70 ||
                     (op==0x0f && i<s.size() && (s[i]&0xf0)==0x80))) {
            const auto cc = op==0x0f ? s[i++] : op;
            const unsigned size = op==0x0f || op==0xe9 ? 4 : 1;
            if (s.size()-i < size) return 0;
            const auto delta = integer::sext(immediate(size),8*size);
            const auto target = b.end + i + delta;
            if (!target || target>=limit) return 0;
            b.edge=Edge::branch;
            b.target=target;
            if (op!=0xeb && op!=0xe9) b.condition=cc&15;
            return i;
        }
        if (op==0xc4 || op==0xc5) why="vex";
        if (op==0x0f) why="extended";
        if (op==0xe8 || op==0xc3 || op==0xff) why="control";
        if (i>=s.size()) return 0;
        const unsigned modrm=s[i++];
        const unsigned rm=(modrm&7) | ((rex&1)<<3), reg=((modrm>>3)&7) | ((rex&4)<<1);
        if (modrm<0xc0) {
            // A data operand is a separate block. A failed proof cannot
            // skip a prior register change or replay a completed store.
            if (b.count || (op!=0x8b && op!=0x89 && op!=0x8d)) return 0;
            auto m=decode_operand(s);
            if (!m.length || (m.width!=4 && m.width!=8)) return 0;
            b.operand=m;
            if (m.store) {
                load(m.reg,8,wide);
                word(wide?0xc89ffc28:0x889ffc28); // STLR X8/W8,[X1]
            } else {
                if (m.lea) word(wide?0xaa0103e8:0x2a0103e8); // MOV X8/W8,X1/W1
                else word(wide?0xc8dffc28:0x88dffc28); // LDAR X8/W8,[X1]
                store(m.reg,8);
            }
            return m.length;
        }
        if (op==0xff && ((modrm>>3)&7)==4 && !b.count) {
            b.edge=Edge::indirect;
            b.target=rm;
            load(rm,8,true);
            word(0xf9000048); // STR X8,[X2]. Only the owner resolves this guest PC.
            return i;
        }
        if (op==0x89 || op==0x8b) {
            load(op==0x89?reg:rm,8,wide);
            store(op==0x89?rm:reg,8);
            return i;
        }
        const bool imm=op==0x83 || op==0x81;
        const bool test=op==0x85;
        if (!imm && !test && !(op<=0x3b && (op&5)==1)) return 0;
        const unsigned kind=imm ? ((modrm>>3)&7) : test ? 4 : op>>3;
        // ADD, OR, AND, SUB, XOR, CMP. ADC/SBB consume earlier flags.
        constexpr uint32_t alu[]{0x0b09010a,0x2a09010a,0,0,0x0a09010a,0x4b09010a,0x4a09010a,0x4b09010a};
        const auto n=op==0x83 ? 1u : 4u;
        if (!alu[kind] || (imm && s.size()-i<n)) return 0;
        const bool reverse=!imm && (op&2);
        const auto dst=reverse?reg:rm;
        load(dst,8,wide);
        if (imm) literal(9,integer::sext(immediate(n),n*8));
        else load(reverse?rm:reg,9,wide);
        word(alu[kind] | (wide?0x80000000:0)); // ALU X10/W10,X8/W8,X9/W9
        if (!test && kind!=7) store(dst,10);
        word(0xa900244a); // STP X10,X9,[X2] for the last arithmetic flags
        b.flags=kind==0 ? Flags::add : kind==5 || kind==7 ? Flags::sub : Flags::logic;
        b.bits=bits;
        return i;
    }

    void build(Block& b, FexMemory& mem, uint64_t pc, bool single) {
        b.end=pc;
        Fetch fetch;
        do {
            const auto length=instruction(b,fetch.at(mem,b.end));
            if (!length) break;
            b.end+=length;
            ++b.count;
        } while (!single && b.count<max_insns && b.edge==Edge::fallthrough && !b.operand.length);
        if (b.count) word(0xd65f03c0); // RET to the single owner
    }
};
}

struct Compiler::Impl {
    static constexpr size_t capacity=16u<<20, max_entries=131072;
    uint8_t* slab{};
    size_t used{};
    uint64_t epoch{};
    std::unordered_map<uint64_t,Block> index;
    uint64_t probes{}, entries{}, charges{}, misses{}, compiled{}, bytes{}, setup_ns{},
             compile_ns{}, publish_ns{}, checked{}, unsupported{}, denied{}, invalidations{}, full{};

    Impl() {
        auto begin=now();
        if (pthread_jit_write_protect_supported_np()) {
            auto* p=mmap(nullptr,capacity,PROT_READ|PROT_WRITE|PROT_EXEC,MAP_ANON|MAP_PRIVATE|MAP_JIT,-1,0);
            if (p!=MAP_FAILED) slab=static_cast<uint8_t*>(p);
        }
        auto end=now();
        setup_ns=end-begin;
        trace_interval("lookup",begin,end);
        if (!slab) std::fprintf(stderr,"ARM_COLD_UNAVAILABLE jit_allocation\n");
    }
    ~Impl() { if (slab) munmap(slab,capacity); }

    const Block* get(FexMemory& mem, uint64_t pc, bool single=false) {
        const auto key=pc | (uint64_t(single)<<63);
        const auto lookup=trace_now();
        if (auto it=index.find(key); it!=index.end()) return &it->second;
        if (index.size()>=max_entries) { ++full; return nullptr; }
        const auto start=now();
        trace_interval("lookup",lookup,start);
        auto& b=index[key];
        Builder out;
        out.build(b,mem,pc,single);
        if (b.edge!=Edge::service) ++misses;
        const size_t size=out.used*sizeof(uint32_t);
        const auto generated=now();
        compile_ns+=generated-start;
        trace_interval("codegen",start,generated);
        if (!b.count) {
            if (b.edge!=Edge::service) trace_miss(pc,out.why,generated-start);
            return &b;
        }
        if (size>capacity-used) {
            b={};
            ++full;
            trace_miss(pc,"capacity",generated-start);
            return nullptr;
        }
        // All entries in this slab are produced by this emitter. A guest
        // never supplies ARM bytes, pointer values or a writable code alias.
        const auto before=now();
        pthread_jit_write_protect_np(0);
        std::memcpy(slab+used,out.code.data(),size);
        pthread_jit_write_protect_np(1);
        sys_icache_invalidate(slab+used,size);
        b.entry=reinterpret_cast<Entry>(slab+used);
        used+=size;
        ++compiled;
        bytes+=size;
        const auto end=now();
        publish_ns+=end-before;
        trace_interval("publish",before,end);
        return &b;
    }
};

Compiler::Compiler() : impl(std::make_unique<Impl>()) {}
Compiler::~Compiler() = default;
bool Compiler::active() const { return impl->slab; }
void Compiler::first_guest() {
    if (!started) { started=true; trace_guest(); }
}
void Compiler::checked_attempt() { ++impl->checked; first_guest(); }

bool Compiler::run(FexMemory& mem, arm_native::Bank& bank, uint64_t stop, uint64_t service, uint8_t& cancel) {
    auto& s=*impl;
    // Text changes only at paused-engine boundaries. No code pointer or
    // memory grant survives this call outside the epoch-keyed index.
    if (s.epoch!=mem.text_epoch()) {
        if (s.epoch) ++s.invalidations;
        s.index.clear();
        s.used=0;
        s.epoch=mem.text_epoch();
    }
    while (bank.left && bank.pc && bank.pc<limit && bank.pc!=stop && bank.pc!=service &&
           !std::atomic_ref(cancel).load(std::memory_order_relaxed)) {
        const auto pc=bank.pc;
        const auto* b=s.get(mem,pc);
        if (b && b->edge==Edge::service) break;
        ++s.probes;
        if (b && (bank.left<b->count || stop-pc<b->end-pc || service-pc<b->end-pc))
            b=s.get(mem,pc,true);
        if (!b || !b->entry) {
            auto* code=mem.text(pc);
            if (!code || *code==0xcc) break;
            ++s.unsupported;
            return true;
        }
        if (b->edge==Edge::indirect && (bank.gpr[b->target]>=limit || !bank.gpr[b->target]))
            return true;
        uint64_t operand{};
        const auto& m=b->operand;
        if (m.length) {
            const auto addr=m.address(bank.gpr,pc);
            if (m.lea) operand=addr;
            else {
                if (addr<limit && !(addr&(m.width-1)))
                    operand=reinterpret_cast<uintptr_t>(m.store ? mem.lookup(addr,m.width,6)
                                                               : mem.ordinary_read(addr,m.width));
                if (!operand) { ++s.denied; return true; }
            }
        }
        Result result{};
        first_guest();
        b->entry(bank.gpr,operand,&result);
        if (b->flags==Flags::logic) integer::logic(bank.flags,result.value,b->bits);
        else if (b->flags!=Flags::none) {
            const bool sub=b->flags==Flags::sub;
            const auto lhs=sub ? result.value+result.rhs : result.value-result.rhs;
            integer::add(bank.flags,lhs,result.rhs,b->bits,sub);
        }
        bank.pc=b->end;
        if (b->edge==Edge::indirect) bank.pc=result.value;
        if (b->edge==Edge::branch && (b->condition==16 || integer::cond(bank.flags,b->condition)))
            bank.pc=b->target;
        bank.left-=b->count;
        s.charges+=b->count;
        ++s.entries;
    }
    return false;
}

void Compiler::report(uint64_t sequence) const {
    const auto& s=*impl;
    std::fprintf(stderr,"ARM_COLD frame=%llu probes=%llu entries=%llu charges=%llu misses=%llu "
                 "compiled=%llu bytes=%llu setup_ns=%llu compile_ns=%llu publish_ns=%llu "
                 "checked=%llu unsupported=%llu memory=%llu invalidations=%llu full=%llu\n",
                 sequence,s.probes,s.entries,s.charges,s.misses,s.compiled,s.bytes,s.setup_ns,
                 s.compile_ns,s.publish_ns,s.checked,s.unsupported,s.denied,s.invalidations,s.full);
}
}
