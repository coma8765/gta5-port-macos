#include "cold_compiler.hpp"
#include "cold_trace.hpp"
#include "cold_rebuild.hpp"
#include "cold_access.hpp"
#include "cold_vector.hpp"
#include "cold_profile.hpp"
#include "cold_cycles.hpp"
#include "cold_recurrence.hpp"
#include "fex_memory.hpp"
#include "fex_operand.hpp"
#include "guest_integer.hpp"
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <sys/mman.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <system_error>
#include <thread>
#include <unordered_map>

namespace ps5::cpu::cold {
namespace {
constexpr uint64_t limit = 1ull<<47;
constexpr unsigned max_insns = 16;
uint64_t now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Generated leaves only see the session banks, a checked RAM grant, LEA
// value or condition, and a private result. No host branches to guest values.
struct Result { uint64_t value, rhs; };
// Only vector leaves borrow X5/X6 for the split banks and Q0/Q1
// as scratch. Integer leaves may freely clobber these caller-saved registers.
using Entry = uint64_t (*)(uint64_t*, uint64_t, Result*, uint64_t, const uint8_t*, void*, void*);
enum class Flags { none, add, sub, dec, logic, imul, shift_left, shift_right, sbb };
enum class Edge { fallthrough, branch, indirect, call, call_reg, ret, push, pop, service };
enum class Tier { baseline, queued, optimized, declined };
enum class Shape : uint8_t {
    eligible, no_flags, condition, two_memory, two_vector, two_lea, two_other,
    many, checked, control, unknown, depth, count
};
struct Block {
    Entry entry{};
    uint64_t generation{};
    uint64_t end{}, target{};
    FexOperand operand{};
    VectorLeaf vector;
    unsigned count{}, bits{}, condition{16};
    Flags flags{};
    Edge edge{};
    bool backedge{}, empty_branch{};
    uint8_t sampled{};
    Shape shape{};
    bool reused{};
    Tier tier{};
    unsigned taken{};
    // Direct edges retain a record per successor, including a checked
    // boundary or service. Indirect sites cache only generated entries.
    struct Link { uint64_t pc{}; Block* block{}; };
    Link links[2]{};
    unsigned replace{};
    bool load_tail{};
    uint8_t predicate{16};
    uint16_t traits{};
    CheckedProfile::Site* site{};
    bool indirect() const { return edge==Edge::indirect || edge==Edge::call_reg || edge==Edge::ret; }
};

// Diagnostic only. Sample direct backward edges once at the optimizer's
// threshold. Inspect already decoded records without fetching or installing
// targets. A backwards jump alone does not prove that a cycle executed.
struct Admission {
    struct Counts {
        uint64_t n[static_cast<unsigned>(Shape::count)]{};
        uint64_t& operator[](Shape kind) { return n[static_cast<unsigned>(kind)]; }
        void report(const char* tag, uint64_t frame) const {
            auto count=[&](Shape kind) { return n[static_cast<unsigned>(kind)]; };
            std::fprintf(stderr,"%s frame=%llu eligible=%llu no_flags=%llu condition=%llu "
                         "two_memory=%llu two_vector=%llu two_lea=%llu two_other=%llu many=%llu "
                         "checked=%llu control=%llu unknown=%llu depth=%llu\n",tag,frame,
                         count(Shape::eligible),count(Shape::no_flags),count(Shape::condition),
                         count(Shape::two_memory),count(Shape::two_vector),count(Shape::two_lea),
                         count(Shape::two_other),count(Shape::many),count(Shape::checked),
                         count(Shape::control),count(Shape::unknown),count(Shape::depth));
        }
    } sites, edges;
    uint64_t single{}, negative{}, services{}, memory{}, vector{}, lea{}, max_length{}, other_split{},
             transfers{}, forward{}, interior{}, backward{}, eligible{}, taken{}, warmup{}, hot{},
             live_flags{}, other_condition{}, with_memory{}, with_vector{};

    static bool ram(const Block& b) {
        return b.vector ? b.vector.memory : b.operand.length && !b.operand.lea;
    }

    static void cycle_traits(Block& b, bool step) {
        using C=CycleProfile;
        if (ram(b)) b.traits|=b.operand.store ? C::write : C::read;
        if (b.vector) b.traits|=C::vector;
        if (b.operand.lea) b.traits|=C::lea;
        if (b.edge==Edge::branch) b.traits|=C::branch;
        if (b.indirect() || b.edge==Edge::call) b.traits|=C::transfer;
        if (b.edge==Edge::push || b.edge==Edge::pop || b.edge==Edge::call ||
            b.edge==Edge::call_reg || b.edge==Edge::ret) b.traits|=C::stack;
        if (b.flags!=Flags::none) b.traits|=C::flags;
        if (b.flags==Flags::dec || b.predicate!=16 || (b.condition!=16 && b.flags==Flags::none)) b.traits|=C::live;
        if (b.condition!=16 && b.condition!=4 && b.condition!=5) b.traits|=C::other_cc;
        if (b.backedge && b.flags!=Flags::none) b.traits|=C::eligible;
        if (step) b.traits|=C::split;
    }
    static DirectExtent extent(const Block& b, uint32_t flags) {
        const bool other=b.flags!=Flags::none && (b.bits<32 ||
            (b.flags!=Flags::add && b.flags!=Flags::sub && b.flags!=Flags::logic));
        // The target can equal the fallthrough PC. Use the committed flags.
        return {b.end,b.target,other,b.condition!=16,b.condition!=16 && integer::cond(flags,b.condition)};
    }
    // The full observer sees an already completed leaf. Scalar register
    // bodies and load tails lack a complete write mask, so later effective
    // addresses conservatively treat every GPR as changed.
    [[gnu::noinline]] static void retired(CycleProfile& cycles, const Block& b, const Access& access,
            uint64_t pc, const arm_native::Bank& bank, uint64_t addr, uint64_t repeated, bool invoked) {
        const auto& m=b.operand;
        const bool misaligned=ram(b) && (addr & (m.width-1));
        GroupOperand o;
        if (b.edge==Edge::fallthrough && !(b.traits&CycleProfile::split)) {
            if (ram(b)) {
                o.address=addr;
                o.width=m.width;
                o.range=access.observed(addr,m.width,m.store);
                o.copy=misaligned && (m.compare || b.load_tail);
                if (m.base!=FexOperand::none) o.inputs|=1u<<m.base;
                if (m.index!=FexOperand::none) o.inputs|=1u<<m.index;
            }
            if (!b.vector) {
                if (!m.length || b.load_tail) o.outputs=UINT16_MAX;
                else if (!m.store && !m.compare) o.outputs=1u<<m.reg;
            }
        }
        cycles.native(pc,bank.pc,b.traits|(misaligned?CycleProfile::unaligned:0),
                      b.count,repeated,invoked,extent(b,bank.flags),o);
    }

    void decode(Block& b, uint64_t pc, bool step) {
        if (step) { ++single; b.sampled=UINT8_MAX; }
        else if (b.edge==Edge::service) ++services;
        else if (!b.count) ++negative;
        else if (b.vector) ++vector;
        else if (ram(b)) ++memory;
        else if (b.operand.lea) ++lea;
        else if (b.edge==Edge::fallthrough) {
            if (b.count==max_insns) ++max_length;
            else ++other_split;
        } else if (b.edge!=Edge::branch) ++transfers;
        else if (b.target>=b.end) ++forward;
        else if (b.target>pc) ++interior;
        else {
            ++backward;
            eligible+=b.backedge && b.flags!=Flags::none;
        }
    }

    Shape classify(const Block& b, uint64_t pc, const auto& index) {
        live_flags+=b.condition!=16 && b.flags==Flags::none;
        other_condition+=b.condition!=16 && b.condition!=4 && b.condition!=5;
        if (b.target==pc) {
            if (b.flags==Flags::none) return Shape::no_flags;
            return b.backedge ? Shape::eligible : Shape::condition;
        }
        bool data=false, simd=false;
        auto head=b.target;
        for (unsigned i=0;i<8;++i) {
            auto it=index.find(head);
            if (it==index.end() || it->second.generation!=b.generation) return Shape::unknown;
            const auto& part=it->second;
            if (part.edge!=Edge::fallthrough) return Shape::control;
            if (!part.entry) return Shape::checked;
            if (!data && ram(part)) { ++with_memory; data=true; }
            if (!simd && part.vector) { ++with_vector; simd=true; }
            if (part.end>pc || part.end<=head) return Shape::unknown;
            if (part.end==pc) {
                if (i) return Shape::many;
                if (simd) return Shape::two_vector;
                if (data) return Shape::two_memory;
                return part.operand.lea ? Shape::two_lea : Shape::two_other;
            }
            head=part.end;
        }
        return Shape::depth;
    }

    [[gnu::noinline]] void visit(Block& b, uint64_t pc, uint64_t count,
                                 unsigned threshold, const auto& index) {
        if (!count || b.sampled==UINT8_MAX) return;
        taken+=count;
        if (b.sampled<threshold) {
            const auto early=std::min<uint64_t>(count,threshold-1-b.sampled);
            b.sampled+=early;
            warmup+=early;
            count-=early;
            if (!count) return;
            ++b.sampled;
            ++hot;
            b.shape=classify(b,pc,index);
            ++sites[b.shape];
        }
        edges[b.shape]+=count;
    }

    void report(uint64_t frame) const {
        std::fprintf(stderr,"ARM_COLD_ADMISSION frame=%llu single=%llu negative=%llu service=%llu "
                     "memory=%llu vector=%llu lea=%llu max_length=%llu other_split=%llu "
                     "transfer=%llu forward=%llu interior=%llu backward=%llu eligible=%llu "
                     "taken=%llu warmup=%llu hot=%llu live_flags=%llu other_condition=%llu "
                     "with_memory=%llu with_vector=%llu\n",frame,single,negative,services,memory,vector,
                     lea,max_length,other_split,transfers,forward,interior,backward,eligible,taken,
                     warmup,hot,live_flags,other_condition,with_memory,with_vector);
        sites.report("ARM_COLD_SHAPES",frame);
        edges.report("ARM_COLD_WEIGHT",frame);
    }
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

// x0 = GPRs, x1 = operand, x2 = result, x3 = extra iterations,
// x4 = cancellation byte. x8-x11 are scratch. A call is always isolated.
struct Registers {
    // Never allocate platform X18, callee-saved registers or the scratch
    // registers of the original emitter. Over-capacity leaves stay baseline.
    static constexpr unsigned pool[]{5,6,7,12,13,14,15};
    unsigned host[16]{}, count{}, dirty{};
    bool overflow{};
    unsigned map(unsigned reg) {
        if (host[reg]) return host[reg];
        if (count==std::size(pool)) { overflow=true; return pool[0]; }
        return host[reg]=pool[count++];
    }
};
using Words=std::array<uint32_t,8*max_insns+24>;
struct Builder {
    Words code;
    Registers* resident{};
    unsigned used{};
    const char* why{"opcode"};
    void word(uint32_t value) { code.at(used++) = value; }
    void load(unsigned reg, unsigned dst, bool wide) {
        if (resident) word((wide?0xaa0003e0:0x2a0003e0) | (resident->map(reg)<<16) | dst);
        else word((wide ? 0xf9400000 : 0xb9400000) | (reg << (wide?10:11)) | dst);
    }
    void store(unsigned reg, unsigned src) {
        if (resident) {
            resident->dirty |= 1u<<reg;
            word(0xaa0003e0 | (src<<16) | resident->map(reg));
        } else word(0xf9000000 | (reg<<10) | src);
    }
    void literal(unsigned dst, uint64_t value) {
        word(0xd2800000 | ((value & 0xffff)<<5) | dst); // MOVZ
        for (unsigned i=1; (value>>=16)!=0; ++i)
            word(0xf2800000 | (i<<21) | ((value & 0xffff)<<5) | dst); // MOVK
    }
    // D1 /4,/5,/7 and C1 /4,/5,/7. Preserve X10:X9 across a masked
    // zero count so an earlier flag producer still owns the loop exit.
    unsigned shift(Block& b, std::span<const uint8_t> s, unsigned i, unsigned op, unsigned rex) {
        if (i+(op==0xc1)>=s.size()) return 0;
        const unsigned modrm=s[i++];
        const unsigned group=(modrm>>3)&7;
        if (modrm<0xc0 || (group!=4 && group!=5 && group!=7)) return 0;
        const unsigned reg=(modrm&7) | ((rex&1)<<3);
        const bool wide=rex&8;
        const unsigned bits=wide?64:32;
        const unsigned n=op==0xd1 ? 1 : s[i++]&(bits-1);
        if (!n) {
            if (!wide) {
                load(reg,8,false);
                store(reg,8); // A 32-bit write still clears the high half.
            }
            return i;
        }
        load(reg,8,wide);
        // ORR Wd,WZR,W8,{LSL,LSR,ASR} #k or the X-register equivalent.
        // The penultimate result supplies the outgoing bit and prior sign.
        const unsigned kind=group==4?0:group==5?1:2;
        const auto mov=(wide?0xaa0803e0u:0x2a0803e0u) | (kind<<22);
        word(mov | (n<<10) | 10);
        word(mov | ((n-1)<<10) | 9);
        store(reg,10);
        if (!resident) word(0xa900244a); // STP X10,X9,[X2]
        b.flags=group==4 ? Flags::shift_left : Flags::shift_right;
        b.bits=bits;
        return i;
    }
    // Sign-extended imm8/imm32 takes at most two words, including -1.
    void signed_rhs(uint64_t raw, unsigned bits) {
        const auto value=integer::sext(raw,bits);
        if (value>>63) {
            word(0x92800009 | ((~value&0xffff)<<5)); // MOVN X9,#imm16
            if ((value>>16 & 0xffff)!=0xffff)
                word(0xf2a00009 | ((value>>16 & 0xffff)<<5)); // MOVK X9,#imm16,LSL #16
        } else literal(9,value);
    }
    // 32/64-bit ModRM register only. Read both inputs before either write,
    // including F7 /5 where the source may itself be RAX or RDX.
    unsigned imul(Block& b, std::span<const uint8_t> s, unsigned i, unsigned op, unsigned rex) {
        const bool pair=op==0xf7, wide=rex&8;
        const unsigned n=op==0x69?4:op==0x6b?1:0;
        if (i+n>=s.size()) return 0;
        const unsigned modrm=s[i++];
        if (modrm<0xc0) return 0;
        const unsigned src=(modrm&7) | ((rex&1)<<3);
        const unsigned dst=pair ? 0 : ((modrm>>3)&7) | ((rex&4)<<1);
        load(src,8,wide);
        if (n) {
            uint64_t raw{};
            std::memcpy(&raw,s.data()+i,n);
            signed_rhs(raw,n*8);
        } else load(dst,9,wide);
        if (wide) {
            word(0x9b097d0a); // MUL X10,X8,X9
            word(0x9b497d09); // SMULH X9,X8,X9
        } else {
            word(0x9b297d0a); // SMULL X10,W8,W9
            word(0xd360fd49); // LSR X9,X10,#32
            word(0x2a0a03ea); // MOV W10,W10 (also clears high bits for CBZ)
        }
        store(dst,10);
        if (pair) store(2,9);
        if (!resident) word(0xa900244a); // STP X10,X9,[X2]
        b.flags=Flags::imul;
        b.bits=wide?64:32;
        return i+n;
    }
    void push_x8() {
        word(0xc89ffc28); // STLR X8,[X1]
        load(4,8,true);
        word(0xd1002108); // SUB X8,X8,#8
        store(4,8);
    }
    void push_return(uint64_t pc) {
        literal(8,pc);
        push_x8();
    }
    void stack_register(Block& b, unsigned reg, bool push) {
        b.edge=push ? Edge::push : Edge::pop;
        if (push) {
            load(reg,8,true); // PUSH RSP stores its value before the decrement.
            push_x8();
        } else {
            word(0xc8dffc28); // LDAR X8,[X1]
            store(reg,8);
            if (reg==4) return; // POP RSP overwrites the implicit increment.
            load(4,8,true);
            word(0x91002108); // ADD X8,X8,#8
            store(4,8);
        }
    }

    // i points at ModRM after a recognized widening opcode. All source
    // bits are read before the destination is updated, including AH -> AX.
    unsigned widen(Block& b, std::span<const uint8_t> s, unsigned rex, unsigned i,
                   bool partial=false) {
        if (i>=s.size()) return 0;
        const auto op=s[i-1];
        const bool sign=op==0x63 || op==0xbe || op==0xbf;
        const unsigned width=op==0x63 ? 4 : 1+(op&1);
        const unsigned modrm=s[i], dst=((modrm>>3)&7) | ((rex&4)<<1);
        if (modrm<0xc0) {
            if (b.count || resident) return 0;
            // Use the full offset including any 66 and REX prefixes so
            // RIP-relative operands are based on the next instruction.
            auto m=decode_address(s,i,rex,{.width=width,.wide=bool(rex&8),
                                          .extended=op!=0x63,.opcode=op});
            if (!m.length) return 0;
            if (partial) m.inputs|=1u<<dst;
            b.operand=m;
            word(width==1?0x08dffc28:width==2?0x48dffc28:0x88dffc28); // LDARB/H/W W8,[X1]
            if (sign) {
                const auto extend=rex&8?0x93400108u:0x13000108u; // SXTB/H/W X8/W8,W8
                word(extend | ((width*8-1)<<10));
            }
            i=m.length;
        } else {
            unsigned src=(modrm&7) | ((rex&1)<<3);
            const bool high=width==1 && !rex && src>=4;
            if (high) src-=4;
            if (resident) {
                // SBFX X8/W8 or UBFX W8. W8 always clears the upper half.
                const auto extract=sign ? (rex&8?0x93400008u:0x13000008u) : 0x53000008u;
                const unsigned shift=high?8:0;
                word(extract | (shift<<16) | ((shift+width*8-1)<<10) | (resident->map(src)<<5));
            } else {
                // Combine extraction and extension in one bank load:
                // LDRB/H W8, LDRSB/H W8 or X8, or LDRSW X8.
                const auto opc=!sign ? 1u : rex&8 ? 2u : 3u;
                const auto size=width==1 ? 0u : width==2 ? 1u : 2u;
                word(0x39000008 | (size<<30) | (opc<<22) | (((8*src+high)/width)<<10));
            }
            ++i;
        }
        if (!partial) store(dst,8);
        else if (!resident) word(0x79000008 | (dst<<12)); // STRH W8,[X0,#8*dst]
        else {
            word(0xb3403d00 | resident->map(dst)); // BFXIL Xdst,X8,#0,#16
            resident->dirty |= 1u<<dst;
        }
        return i;
    }

    unsigned immediate_store(Block& b, std::span<const uint8_t> s) {
        if (b.count || resident) return 0;
        const auto m=decode_store_imm(s);
        if (!m.length) return 0;
        const unsigned n=m.width==8?4:m.width;
        const unsigned size=std::countr_zero(m.width);
        uint32_t value{};
        std::memcpy(&value,s.data()+m.length-n,n);
        b.operand=m;
        if (value) {
            literal(8,value);
            if (size==3 && (value>>31)) word(0x93407d08); // SXTW X8,W8
        }
        // X1 is a complete writable RAM grant. As for vector stores,
        // use an ordered plain store so misalignment cannot trap STLR.
        word(0xd5033bbf); // DMB ISH
        word(0x39000020 | (size<<30) | (value?8:31)); // STRB/H/W/X to [X1]
        return m.length;
    }

    unsigned compare_memory(Block& b, std::span<const uint8_t> s) {
        if (b.count || resident) return 0;
        const bool half=s[0]==0x66;
        unsigned i=half;
        if (i==s.size()) return 0;
        const unsigned rex=(s[i]&0xf0)==0x40 ? s[i++] : 0;
        if (i==s.size() || (rex&8)) return 0;
        const auto op=s[i++];
        const bool immediate=op==0x81 || op==0x83;
        if (!immediate && (half || (op!=0x39 && op!=0x3b))) return 0;
        auto m=decode_address(s,i,rex,{});
        if (!m.length) return 0;
        m.width=half?2:4;
        m.opcode=op;
        m.compare=true;
        if (immediate) {
            const unsigned n=op==0x83?1:m.width;
            if ((m.reg&7)!=7 || s.size()-m.length<n) return 0;
            uint64_t value{};
            std::memcpy(&value,s.data()+m.length,n);
            m.length+=n; // RIP-relative addressing includes the trailing immediate.
            if (n==1) value=integer::sext(value,8)&integer::mask(m.width*8);
            literal(9,value);
        } else {
            m.inputs|=1u<<m.reg;
            load(m.reg,op==0x3b?8:9,false);
        }
        // 39 and /7 subtract from memory, 3B subtracts from the register.
        // Pass result and RHS to the usual flag helper without a GPR write.
        word(half?0x48dffc28:op==0x3b?0x88dffc29:0x88dffc28); // LDARH W8 or LDAR W9/W8,[X1]
        word(0x4b09010a); // SUB W10,W8,W9
        word(0xa900244a); // STP X10,X9,[X2]
        b.operand=m;
        b.flags=Flags::sub;
        b.bits=m.width*8;
        return m.length;
    }

    // A high byte is selected only in the absence of every REX prefix.
    // Use the same lane for little-endian bank accesses and resident GPRs.
    struct Lane {
        unsigned reg;
        bool high, half;
        unsigned offset() const { return ((8*reg+high)/(half?2:1))<<10; }
    };
    static Lane lane(unsigned reg, unsigned rex, bool half=false) {
        const bool high=!half && !rex && reg>=4;
        return {high?reg-4:reg,high,half};
    }
    void read_lane(Lane src) {
        if (!resident) {
            word((src.half?0x79400008:0x39400008)|src.offset()); // LDRH/B W8,[X0,#offset]
            return;
        }
        const unsigned shift=src.high?8:0;
        word(0x53000008 | (shift<<16) | ((shift+(src.half?15:7))<<10) |
             (resident->map(src.reg)<<5)); // UBFX W8,Wsrc
    }
    void write_lane(Lane dst, unsigned src) {
        if (!resident) {
            word((dst.half?0x79000000:0x39000000)|dst.offset()|src); // STRH/B
            return;
        }
        // BFI Xdst,Xsrc,#8,#8 for AH..BH, otherwise BFXIL at bit zero.
        word(0xb3400000 | (dst.high?56u<<16:0) | ((dst.half?15:7)<<10) |
             (src<<5) | resident->map(dst.reg));
        resident->dirty |= 1u<<dst.reg;
    }

    unsigned byte_logic(Block& b, std::span<const uint8_t> s, unsigned rex, unsigned i) {
        const auto op=s[i-1];
        unsigned reg=0; // 24 and A8 always select AL.
        if (op==0x80 || op==0xf6) {
            // Only /4 AND and /0 TEST with a register destination.
            if (i>=s.size() || (s[i]&0xf8)!=(op==0x80?0xe0:0xc0)) return 0;
            reg=(s[i++]&7) | ((rex&1)<<3);
        }
        if (i>=s.size()) return 0;
        const auto src=lane(reg,rex);
        read_lane(src);
        literal(9,s[i++]);
        word(0x0a09010a); // AND W10,W8,W9. X10 holds the exact zero-extended byte for JZ/JNZ.
        if (op==0x80 || op==0x24) write_lane(src,10);
        if (!resident) word(0xa900244a);
        b.flags=Flags::logic;
        b.bits=8;
        return i;
    }

    // X1 holds the predicate from the entry flags. Start a fresh leaf
    // after arithmetic or a RAM load and never repeat with stale flags.
    unsigned conditional(Block& b, std::span<const uint8_t> s, unsigned rex, unsigned i, bool half=false) {
        if (resident || i+1>=s.size() || s[i+1]<0xc0 || b.flags!=Flags::none) return 0;
        const auto op=s[i++], modrm=s[i++];
        const unsigned cc=op&15;
        if (b.count && b.predicate!=cc) return 0; // Includes register_tail's first instruction.
        const bool set=(op&0xf0)==0x90;
        if ((half && set) || (!set && (op&0xf0)!=0x40)) return 0;
        const unsigned rm=(modrm&7) | ((rex&1)<<3);
        b.predicate=cc;
        if (set) {
            // SETcc ignores ModRM.reg and all REX bits except the lane selection.
            write_lane(lane(rm,rex),1);
        } else {
            const bool wide=rex&8;
            const unsigned dst=((modrm>>3)&7) | ((rex&4)<<1);
            load(rm,9,wide);
            load(dst,10,wide);
            word(0x7100003f); // CMP W1,#0
            word(wide?0x9a8a1128:0x1a8a1128); // CSEL X8/W8,X9/W9,X10/W10,NE
            if (half) write_lane(lane(dst,rex,true),8);
            else store(dst,8); // A false CMOV r32 also clears the high half.
        }
        return i;
    }

    unsigned narrow_move(Block& b, std::span<const uint8_t> s, unsigned rex) {
        const bool half=s[0]==0x66;
        unsigned i=half?1:!!rex;
        if (half) {
            if (i<s.size() && (s[i]&0xf0)==0x40) rex=s[i++];
            if ((rex&8) || i+1>=s.size()) return 0;
            if (s[i]==0x0f && (s[i+1]==0xb6 || s[i+1]==0xbe))
                return widen(b,s,rex,i+2,true);
            if (s[i]==0x0f) return conditional(b,s,rex,i+1,true);
            if (s[i]!=0x89 && s[i]!=0x8b) return 0;
        }
        if (i+1<s.size() && s[i+1]>=0xc0) {
            const auto modrm=s[i+1];
            const auto rm=lane((modrm&7) | ((rex&1)<<3),rex,half);
            const auto reg=lane(((modrm>>3)&7) | ((rex&4)<<1),rex,half);
            const bool reverse=s[i]&2;
            read_lane(reverse?rm:reg); // Preserve aliases, e.g. MOV AH,AL.
            write_lane(reverse?reg:rm,8);
            return i+2;
        }
        if (b.count || resident) return 0;
        FexOperand m;
        bool high=false;
        if (half) {
            m=decode_operand(s);
            if (!m.length || !m.word_move || m.width!=2) return 0;
        } else {
            const unsigned opcode_index=!!rex;
            m=decode_address(s,opcode_index+1,rex,{});
            if (!m.length) return 0;
            m.width=1;
            m.opcode=s[opcode_index];
            m.store=m.opcode==0x88;
            // Any REX prefix, even 0x40, suppresses AH/CH/DH/BH.
            high=!rex && m.reg>=4;
            if (high) m.reg-=4;
            m.inputs|=1u<<m.reg;
        }
        b.operand=m;
        // X1 holds the already proved operand. Select only the requested
        // byte(s) of the little-endian GPR bank so loads preserve every
        // other bit, including when the destination formed the address.
        const unsigned offset=((8*m.reg+high)/m.width)<<10;
        if (m.store) {
            word((half?0x79400008:0x39400008)|offset); // LDRH/B W8,[X0,#offset]
            word(half?0x489ffc28:0x089ffc28); // STLRH/B W8,[X1]
        } else {
            word(half?0x48dffc28:0x08dffc28); // LDARH/B W8,[X1]
            word((half?0x79000008:0x39000008)|offset); // STRH/B W8,[X0,#offset]
        }
        return m.length;
    }

    unsigned instruction(Block& b, std::span<const uint8_t> s) {
        if (s.empty()) { why="fetch"; return 0; }
        if (s[0]==0xc4 || s[0]==0xc5) {
            why="vex";
            if (b.count) return 0;
            return b.vector.build(s,b.operand,[&](uint32_t op){ word(op); });
        }
        if (s[0]==0xcc) {
            if (!b.count) b.edge=Edge::service;
            return 0;
        }
        const unsigned rex = (s[0]&0xf0)==0x40 ? s[0] : 0;
        unsigned i = !!rex;
        if (i==s.size()) { why="truncated"; return 0; }
        const auto op = s[i++];
        if (op==0xc6 || op==0xc7 || s[0]==0x66)
            if (auto length=immediate_store(b,s)) return length;
        const bool compare=op==0x81 || op==0x83 || op==0x39 || op==0x3b;
        if (s[0]==0x66 || (compare && i<s.size() && s[i]<0xc0)) {
            if (auto length=compare_memory(b,s)) return length;
        }
        if (s[0]==0x66 || op==0x88 || op==0x8a) return narrow_move(b,s,rex);
        if (op==0x24 || op==0xa8 || op==0x80 || op==0xf6) return byte_logic(b,s,rex,i);
        const bool wide = rex&8;
        const auto bits = wide ? 64u : 32u;
        auto immediate = [&](unsigned n) {
            uint64_t v{};
            std::memcpy(&v,s.data()+i,n);
            i+=n;
            return v;
        };
        if (op==0x90 && !rex) { word(0xd503201f); return i; }
        if (op==0xc1 || op==0xd1) return shift(b,s,i,op,rex);
        if (op==0x69 || op==0x6b || (op==0x0f && i<s.size() && s[i]==0xaf))
            return imul(b,s,i+(op==0x0f),op,rex);
        if (op>=0xb8 && op<=0xbf) {
            if (s.size()-i < bits/8) return 0;
            literal(8,immediate(bits/8));
            store((op&7) | ((rex&1)<<3),8);
            return i;
        }
        // Long-mode register PUSH/POP default to 64 bits, including with
        // REX.B alone. Isolate the access like CALL/RET for precise retry.
        const bool group_push=op==0xff && i<s.size() && (s[i]&0xf8)==0xf0;
        const bool group_pop=op==0x8f && i<s.size() && (s[i]&0xf8)==0xc0;
        if ((op&0xf0)==0x50 || group_push || group_pop) {
            if (b.count) return 0;
            const auto field=group_push || group_pop ? s[i++] : op;
            stack_register(b,(field&7) | ((rex&1)<<3),group_push || (op&0xf8)==0x50);
            return i;
        }
        if (!rex && op==0xe8) {
            if (b.count || s.size()-i<4) return 0;
            const auto delta=integer::sext(immediate(4),32);
            const auto target=b.end+i+delta;
            if (!target || target>=limit) return 0;
            b.edge=Edge::call;
            b.target=target;
            push_return(b.end+i);
            return i;
        }
        if (!rex && op==0xc3) {
            if (b.count) return 0;
            b.edge=Edge::ret;
            word(0xc8dffc28); // LDAR X8,[X1]
            word(0xf9000048); // STR X8,[X2]. Commit RSP only after target validation.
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
        if (op==0x0f) {
            why="extended";
            if (i<s.size() && (s[i]==0xb6 || s[i]==0xb7 || s[i]==0xbe || s[i]==0xbf))
                return widen(b,s,rex,i+1);
            return conditional(b,s,rex,i);
        }
        if (op==0x63 && wide) return widen(b,s,rex,i);
        auto arithmetic=[&](unsigned kind,unsigned dst,unsigned src,unsigned n,bool test=false) -> unsigned {
            // ADDS and SUBS leave native carry for a subsequent SBB.
            constexpr uint32_t alu[]{0x2b09010a,0x2a09010a,0,0,0x0a09010a,0x6b09010a,0x4a09010a,0x6b09010a};
            if (!alu[kind] || s.size()-i<n) return 0;
            load(dst,8,wide);
            if (n) signed_rhs(immediate(n),n*8);
            else load(src,9,wide);
            word(alu[kind] | (wide?0x80000000:0)); // ALU X10/W10,X8/W8,X9/W9
            if (!test && kind!=7) store(dst,10);
            if (!resident) word(0xa900244a); // STP X10,X9,[X2] for the last arithmetic flags
            b.flags=kind==0 ? Flags::add : kind==5 || kind==7 ? Flags::sub : Flags::logic;
            b.bits=bits;
            return i;
        };
        // Accumulator immediates have no ModRM. Only REX.W affects them.
        if (op==0xa9) return arithmetic(4,0,0,4,true);
        if (op<=0x3d && (op&7)==5) return arithmetic(op>>3,0,0,4);
        if (op==0xe8 || op==0xc3 || op==0xff) why="control";
        if (i>=s.size()) return 0;
        const unsigned modrm=s[i++];
        const unsigned rm=(modrm&7) | ((rex&1)<<3), reg=((modrm>>3)&7) | ((rex&4)<<1);
        // SUB r32,m32 only. Resolve the address from the original bank
        // before committing a destination that may alias base or index.
        if (modrm<0xc0 && op==0x2b && !wide) {
            if (b.count) return 0;
            const auto m=decode_operand(s);
            if (!m.length || m.width!=4 || m.store) return 0;
            b.operand=m;
            load(m.reg,8,false);
            word(0x88dffc29); // LDAR W9,[X1]
            word(0x4b09010a); // SUB W10,W8,W9
            store(m.reg,10);
            word(0xa900244a); // STP X10,X9,[X2] for arithmetic flags
            b.flags=Flags::sub;
            b.bits=32;
            return m.length;
        }
        if (modrm<0xc0) {
            // A data operand starts a block. A failed proof cannot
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
        // DEC after a scalar continuation preserves the incoming CF. If
        // earlier arithmetic set it, publish those flags in a separate leaf.
        if (op==0xff && ((modrm>>3)&7)==1) {
            if (b.flags!=Flags::none) return 0;
            load(rm,8,wide);
            literal(9,1);
            word(wide?0xcb09010a:0x4b09010a); // SUB X10/W10,X8/W8,X9/W9
            store(rm,10);
            if (!resident) word(0xa900244a);
            b.flags=Flags::dec;
            b.bits=bits;
            return i;
        }
        if (op==0xff && ((reg&7)==4 || (reg&7)==2) && !b.count) {
            b.edge=(reg&7)==2 ? Edge::call_reg : Edge::indirect;
            b.target=rm;
            load(rm,8,true);
            word(0xf9000048); // STR X8,[X2]. Only the owner resolves this guest PC.
            if (b.edge==Edge::call_reg) push_return(b.end+i);
            return i;
        }
        if (op==0x89 || op==0x8b) {
            load(op==0x89?reg:rm,8,wide);
            store(op==0x89?rm:reg,8);
            return i;
        }
        if (op==0xf7) {
            const unsigned group=reg&7; // REX.R does not extend opcode fields.
            if (group==5) return imul(b,s,i-1,op,rex);
            if (!group) return arithmetic(4,rm,0,4,true);
            if (group!=3) return 0;
            // NEG is 0 minus the original operand. Keep that operand in
            // X9 so both the final flag reconstruction and C9 see it.
            load(rm,9,wide);
            word(wide?0xeb0903ea:0x6b0903ea); // SUBS X10/W10,XZR/WZR,X9/W9
            store(rm,10);
            if (!resident) word(0xa900244a);
            b.flags=Flags::sub;
            b.bits=bits;
            return i;
        }
        if (op==0x83 && (reg&7)==3 && !wide && i<s.size()) {
            // SBCS needs C = !CF. SUBS and SBCS already leave that sense.
            if (b.flags==Flags::none || b.flags==Flags::dec) {
                // Reuse the entry predicate for CF, including loop refresh.
                if (resident || (b.predicate!=16 && b.predicate!=2)) return 0;
                b.predicate=2;
                word(0x6b0103ff); // CMP WZR,W1 (entry CF)
            } else if (b.flags==Flags::add) {
                word(0x1a9f37eb); // CSET W11,CS
                word(0x6b0b03ff); // CMP WZR,W11
            } else if (b.flags==Flags::logic) {
                word(0x6b1f03ff); // CMP WZR,WZR (no borrow)
            } else if (b.flags!=Flags::sub && b.flags!=Flags::sbb) {
                // Shifts and IMUL reconstruct CF at the owner boundary.
                return 0;
            }
            load(rm,8,false);
            const auto y=uint32_t(integer::sext(immediate(1),8));
            word(y>>31 ? 0x12800009 | (~y<<5) : 0x52800009 | (y<<5)); // MOVN/MOVZ W9
            word(0x7a09010a); // SBCS W10,W8,W9
            store(rm,10);
            word(0xaa088129); // ORR X9,X9,X8,LSL #32 (original operands)
            if (!resident) word(0xa900244a);
            b.flags=Flags::sbb;
            b.bits=32;
            return i;
        }
        if (op==0x83 || op==0x81) return arithmetic(reg&7,rm,0,op==0x83?1:4);
        if (op==0x85) return arithmetic(4,rm,reg,0,true);
        if (op>0x3b || (op&5)!=1) return 0;
        return (op&2) ? arithmetic(op>>3,reg,rm,0) : arithmetic(op>>3,rm,reg,0);
    }

    void vector_tail(Block& b, FexMemory& mem, Fetch& fetch, uint64_t pc) {
        // A cancelled run returns the completed count, byte length and
        // dirty mask in W0. The ordinary exit returns zero in X0.
        static_assert(max_insns*15<=UINT8_MAX);
        struct Cut { unsigned branch, bytes, dirty; };
        Cut cuts[max_insns-1];
        while (b.count<max_insns) {
            const auto bytes=fetch.at(mem,b.end);
            if (bytes.empty() || (bytes[0]&0xfe)!=0xc4) break;
            // VINSERTPS can need two inputs, three lane edits and two
            // stores. Reserve the poll, normal RET and all cut exits too.
            uint32_t temp[7];
            unsigned words{};
            VectorLeaf next;
            FexOperand ignored;
            const auto n=next.build(bytes,ignored,[&](uint32_t op){
                if (words<std::size(temp)) temp[words]=op;
                ++words;
            },true);
            if (!n || words>std::size(temp) || used+2+words+2+3*b.count>code.size()) break;
            word(0x08dffc8b); // LDARB W11,[X4]
            cuts[b.count-1]={used,unsigned(b.end-pc),b.vector.writes};
            word(0); // CBNZ W11,cut
            for (unsigned i=0;i<words;++i) word(temp[i]);
            // A write defines both halves of a YMM. Never import a paused
            // source for an operand already defined by this run.
            b.vector.reads|=next.reads&~b.vector.writes;
            b.vector.writes|=next.writes;
            ++b.count;
            b.end+=n;
        }
        // No vector run is a loop. Keep rare exits after its normal RET.
        finish(b,pc);
        for (unsigned i=1;i<b.count;++i) {
            const auto& cut=cuts[i-1];
            code[cut.branch]=0x3500000b | ((used-cut.branch)<<5);
            word(0x52800000 | ((cut.bytes<<8 | i)<<5)); // MOVZ W0,#prefix
            word(0x72a00000 | (cut.dirty<<5)); // MOVK W0,#dirty,LSL #16
            word(0xd65f03c0);
        }
    }

    void register_tail(Block& b, FexMemory& mem, Fetch& fetch) {
        const auto& m=b.operand;
        if (b.count!=1 || b.edge!=Edge::fallthrough || b.flags!=Flags::none || b.vector ||
            !m.length || m.store || m.lea || m.arithmetic || m.compare) return;
        if (m.opcode!=0x8a && m.opcode!=0x8b && m.opcode!=0x63 &&
            !(m.extended && (m.opcode==0xb6 || m.opcode==0xb7 || m.opcode==0xbe || m.opcode==0xbf))) return;

        // Preserve the original cancellation point after committing the
        // load. A non-looping leaf normally returns X3 (zero). Return one
        // only for a cut here, before any suffix result or flag is live.
        const unsigned start=used;
        word(0x08dffc8b); // LDARB W11,[X4]
        word(0x3400006b); // CBZ W11,tail
        word(0xd2800020); // MOV X0,#1
        word(0xd65f03c0); // RET
        Block tail;
        tail.count=1; // instruction() isolates memory, stack and vector ops.
        tail.end=b.end;
        while (tail.count<max_insns) {
            const unsigned at=used;
            const auto n=instruction(tail,fetch.at(mem,tail.end));
            // A load owns X1. End its suffix before any entry predicate.
            if (!n || tail.predicate!=16) { used=at; break; }
            // A register suffix already ends at its direct branch. Keep
            // the same exit and never decode through to either successor.
            // Bare branches already elide their calls. Leave backward
            // and interior edges intact, including hot register loops.
            const bool forward=tail.edge==Edge::branch && tail.count>1 && tail.target>=tail.end+n;
            if ((tail.edge!=Edge::fallthrough && !forward) || tail.operand.length || tail.vector) {
                used=start;
                return;
            }
            ++tail.count;
            tail.end+=n;
            if (forward) break;
        }
        if (tail.count==1 || tail.count==max_insns) { used=start; return; }
        b.load_tail=true;
        b.end=tail.end;
        b.count=tail.count;
        b.flags=tail.flags;
        b.bits=tail.bits;
        b.edge=tail.edge;
        b.target=tail.target;
        b.condition=tail.condition;
    }

    void build(Block& b, FexMemory& mem, uint64_t pc, bool single, bool linking) {
        b.end=pc;
        Fetch fetch;
        do {
            const auto length=instruction(b,fetch.at(mem,b.end));
            if (!length) break;
            b.end+=length;
            ++b.count;
        } while (!single && b.count<max_insns && b.edge==Edge::fallthrough && !b.operand.length);
        if (linking && !single && b.vector.writes) return vector_tail(b,mem,fetch,pc);
        if (linking && !single && b.operand.length && !b.operand.compare) register_tail(b,mem,fetch);
        if (linking && !single && b.operand.compare) {
            // Only absorb one forward Jcc. A backwards edge must return
            // to the owner for a fresh memory read on every iteration.
            const auto tail=fetch.at(mem,b.end);
            const bool short_cc=tail.size()>=2 && (tail[0]&0xf0)==0x70 && tail[1]<0x80;
            const bool near_cc=tail.size()>=6 && tail[0]==0x0f && (tail[1]&0xf0)==0x80 && tail[5]<0x80;
            if (short_cc || near_cc) {
                if (auto n=instruction(b,tail)) {
                    b.end+=n; // Keep operand.length relative to the end of CMP.
                    ++b.count;
                }
            }
        }
        finish(b,pc);
    }

    void finish(Block& b, uint64_t pc) {
        if (!b.count) return;
        // A promoted loop imports the bank once and spills on every exit,
        // including cancellation and a partial remaining budget.
        unsigned head{};
        if (resident) {
            std::move_backward(code.begin(),code.begin()+used,code.begin()+used+resident->count);
            for (unsigned i=0; i<16; ++i)
                if (resident->host[i]) code[head++]=0xf9400000 | (i<<10) | resident->host[i];
            used+=head;
        }
        // A register-only loop can consume its own ZF from the final
        // arithmetic result in X10. Never cross a stop or a budget cut.
        if (!b.operand.length && b.predicate==16 && b.edge==Edge::branch && b.target==pc && (b.condition==16 ||
            ((b.condition==4 || b.condition==5) && b.flags!=Flags::none))) {
            b.backedge=true;
            if (b.condition!=16)
                word(b.condition==5?0xb40000ca:0xb50000ca); // CBZ/CBNZ X10,done
            word(0xb40000a3); // CBZ X3,done
            word(0x08dffc8b); // LDARB W11,[X4]
            word(0x3500006b); // CBNZ W11,done
            word(0xd1000463); // SUB X3,X3,#1
            word(0x14000000 | ((head-used) & 0x03ffffff)); // B loop body
        }
        if (resident) {
            word(0xa900244a); // STP X10,X9,[X2]
            for (unsigned i=0; i<16; ++i)
                if ((resident->dirty>>i)&1) word(0xf9000000 | (i<<10) | resident->host[i]);
        }
        // The owner already evaluates direct edges. A bare branch with
        // no loop body needs only its metadata, not this empty epilogue.
        b.empty_branch=!used && b.count==1 && b.edge==Edge::branch;
        word(0xaa0303e0); // done: MOV X0,X3
        word(0xd65f03c0);
    }
};

// The worker never sees a live engine, host pointer, grant or executable
// address. The owner snapshots at most one validated register-only loop.
struct Job {
    uint64_t pc{}, generation{}, submitted{};
    unsigned length{};
    uint8_t bytes[15*max_insns]{};
};
struct Product {
    Words words{};
    unsigned used{};
    uint64_t queue_ns{}, cpu_ns{};
    void build(const Job& job) {
        Registers regs;
        Builder out;
        out.resident=&regs;
        Block b;
        b.end=job.pc;
        auto input=std::span(job.bytes,job.length);
        while (!input.empty() && b.count<max_insns && b.edge==Edge::fallthrough) {
            auto length=out.instruction(b,input.first(std::min<size_t>(15,input.size())));
            if (!length || b.operand.length || regs.overflow) return;
            input=input.subspan(length);
            b.end+=length;
            ++b.count;
        }
        if (!input.empty() || b.edge!=Edge::branch || b.target!=job.pc ||
            !regs.dirty || b.flags==Flags::none) return;
        out.finish(b,job.pc);
        if (!b.backedge) return;
        used=out.used;
        std::copy_n(out.code.begin(),used,words.begin());
    }
};

// One bounded producer/consumer ring. Only the serialized engine owner
// submits and drains. The worker sleeps when idle and yields CPU priority
// under contention. The owner never waits for an optional compilation.
class Optimizer {
    struct Slot { Job job; Product output; };
    std::array<Slot,8> slots;
    std::atomic<uint64_t> submitted{}, ready{};
    uint64_t consumed{};
    static constexpr uint64_t stop=UINT64_MAX;
    std::thread worker;
    void loop() {
        pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND,0);
        uint64_t cursor{};
        for (;;) {
            auto tail=submitted.load(std::memory_order_acquire);
            if (tail==stop) return;
            if (cursor==tail) {
                submitted.wait(tail);
                continue;
            }
            auto& [job,out]=slots[cursor%slots.size()];
            out.used=0;
            out.queue_ns=now()-job.submitted;
            const auto start=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
            if (job.generation==generation.load(std::memory_order_acquire)) out.build(job);
            out.cpu_ns=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-start;
            ready.store(++cursor,std::memory_order_release);
        }
    }
public:
    std::atomic<uint64_t> generation;
    explicit Optimizer(uint64_t epoch) : generation(epoch) { worker=std::thread([this]{loop();}); }
    ~Optimizer() {
        submitted.store(stop,std::memory_order_release);
        submitted.notify_one();
        worker.join();
    }
    bool enqueue(const Job& input) {
        auto tail=submitted.load(std::memory_order_relaxed);
        if (tail-consumed>=slots.size()) return false;
        slots[tail%slots.size()].job=input;
        submitted.store(tail+1,std::memory_order_release);
        submitted.notify_one();
        return true;
    }
    void consume(auto accept) {
        if (consumed==ready.load(std::memory_order_acquire)) return;
        auto& slot=slots[consumed%slots.size()];
        accept(slot.job,slot.output);
        ++consumed;
    }
};
}

struct Compiler::Impl {
    static constexpr size_t capacity=16u<<20, max_entries=131072;
    uint8_t* slab{};
    size_t used{};
    Limits limits{max_entries,capacity};
    enum class Pressure { none, index, slab } pressure{};
    uint64_t cache_generation{};
    arm_native::WindowCache windows;
    AccessStats access;
    std::unique_ptr<CheckedProfile> profile=trace_enabled()?std::make_unique<CheckedProfile>():nullptr;
    std::unique_ptr<CycleProfile> cycles;
    std::unique_ptr<Recurrence> samples;
    uint64_t epoch{};
    std::unique_ptr<NativeRebuilds> rebuilds;
    std::unordered_map<uint64_t,Block> index;
    const bool linking;
    bool prune{};
    Links links;
    bool optimize;
    std::optional<Optimizer> optimizer;
    Promotions hot;
    static constexpr unsigned threshold=64;
    static_assert(threshold>0 && threshold<UINT8_MAX);
    Admission admission;
    size_t promoted_bytes{};
    struct Hint { uint32_t size; uint64_t generation; };
    std::unordered_map<uint64_t,Hint> hints;
    uint64_t probes{}, entries{}, charges{}, misses{}, compiled{}, bytes{}, setup_ns{},
             compile_ns{}, publish_ns{}, unsupported{}, denied{}, invalidations{};
    std::unique_ptr<GrantTrace> grants;

    explicit Impl(bool enable, bool promote) : linking(enable), optimize(enable && promote) {
        if (profile) {
            // Ordinary C8 skips grant counters and per-leaf path histories.
            const auto* ledger=std::getenv("PS5_ARM_COLD_GRANTS");
            if (ledger && !std::strcmp(ledger,"1"))
                grants=std::make_unique<GrantTrace>();
            const auto* mode=std::getenv("PS5_ARM_COLD_CYCLES");
            if (mode && !std::strcmp(mode,"full"))
                cycles=std::make_unique<CycleProfile>(threshold,max_insns);
            else if (mode && !std::strcmp(mode,"sampled"))
                samples=std::make_unique<Recurrence>();
        }
        auto begin=now();
        bool supported=pthread_jit_write_protect_supported_np()!=0;
#ifdef PS5_TEST_COLD_NO_JIT
        // The signed recovery fixture can veto support, never grant it.
        supported=false;
#endif
        int map_error{};
        if (supported) {
            auto* p=mmap(nullptr,capacity,PROT_READ|PROT_WRITE|PROT_EXEC,MAP_ANON|MAP_PRIVATE|MAP_JIT,-1,0);
            if (p!=MAP_FAILED) slab=static_cast<uint8_t*>(p);
            else map_error=errno;
        }
        auto end=now();
        setup_ns=end-begin;
        trace_interval("lookup",begin,end);
        if (!supported) std::fprintf(stderr,"ARM_COLD_UNAVAILABLE jit_write_protection_unsupported\n");
        else if (!slab) std::fprintf(stderr,"ARM_COLD_UNAVAILABLE jit_allocation errno=%d\n",map_error);
    }
    ~Impl() {
        optimizer.reset();
        if (slab) munmap(slab,capacity);
    }

    Entry publish(const uint32_t* words, size_t size) {
        auto* address=slab+used;
        pthread_jit_write_protect_np(0);
        std::memcpy(address,words,size);
        pthread_jit_write_protect_np(1);
        sys_icache_invalidate(address,size);
        used+=size;
        bytes+=size;
        return reinterpret_cast<Entry>(address);
    }

    void observe(Block& b, FexMemory& mem, uint64_t pc, uint64_t taken) {
        if (b.tier==Tier::optimized) { ++hot.invocations; return; }
        if (b.tier==Tier::queued) { ++hot.coalesced; return; }
        if (b.tier==Tier::declined || b.flags==Flags::none) return;
        b.taken+=std::min<uint64_t>(threshold,taken);
        if (b.taken<threshold) return;
        const auto begin=now();
        Job job{pc,cache_generation,0,static_cast<unsigned>(b.end-pc)};
        Fetch fetch;
        for (unsigned offset=0;offset<job.length;) {
            auto s=fetch.at(mem,pc+offset);
            if (s.empty()) return;
            const auto n=std::min<size_t>(s.size(),job.length-offset);
            std::memcpy(job.bytes+offset,s.data(),n);
            offset+=n;
        }
        if (!optimizer) {
            try { optimizer.emplace(cache_generation); }
            catch (const std::system_error&) { optimize=false; ++hot.declined; return; }
        }
        job.submitted=now();
        if (optimizer->enqueue(job)) {
            b.tier=Tier::queued;
            ++hot.queued;
        } else {
            b.taken=0;
            ++hot.deferred;
        }
        const auto end=now();
        hot.peak_schedule_ns=std::max(hot.peak_schedule_ns,end-begin);
        trace_interval("queue",begin,end);
    }

    void install(FexMemory& mem) {
        // At most one result per safe owner boundary. Until the release
        // store, all links still name the untouched baseline entry.
        optimizer->consume([&](const Job& job,const Product& out) {
            hot.queue_ns+=out.queue_ns;
            hot.cpu_ns+=out.cpu_ns;
            auto it=index.find(job.pc);
            if (cache_generation!=job.generation || epoch!=mem.text_epoch() || it==index.end() ||
                it->second.generation!=epoch || it->second.tier!=Tier::queued ||
                it->second.end-job.pc!=job.length) {
                ++hot.stale;
                return;
            }
            auto& b=it->second;
            const size_t size=out.used*sizeof(uint32_t);
            if (!size || size>limits.bytes-used || promoted_bytes+size>256*1024) {
                b.tier=Tier::declined;
                ++hot.declined;
                return;
            }
            const auto begin=now();
            auto replacement=publish(out.words.data(),size);
            std::atomic_ref(b.entry).store(replacement,std::memory_order_release);
            b.tier=Tier::optimized;
            ++hot.published;
            hot.bytes+=size;
            promoted_bytes+=size;
            const auto end=now();
            publish_ns+=end-begin;
            hot.publish_ns+=end-begin;
            hot.peak_publish_ns=std::max(hot.peak_publish_ns,end-begin);
            trace_interval("publish",begin,end);
        });
    }

    // The owner has returned from both the generated leaf and resolve().
    // Workers hold copied bytes only. A slab rollover also fences pending
    // products, even when the guest text epoch has not changed.
    void reset_slab(FexMemory& mem) {
        if (rebuilds) rebuilds->invalidate(mem.trace_mutations());
        else if (trace_enabled()) rebuilds=std::make_unique<NativeRebuilds>(mem.trace_mutations());
        used=promoted_bytes=0;
        ++cache_generation;
        if (optimizer) optimizer->generation.store(cache_generation,std::memory_order_release);
        pressure=Pressure::none;
    }

    void reclaim_index() {
        // All older epochs were pruned before declaring pressure. Keep
        // queued jobs (at most eight) and give reused leaves a second
        // chance. Reserve a batch of slots even if every leaf was hot.
        size_t keep=limits.entries*3/4;
        for (auto& [key,b] : index) {
            if (b.tier==Tier::queued) continue;
            if (b.entry && b.reused && keep) --keep;
            else b.generation=0;
            b.reused=false;
        }
        // Sever both direct and polymorphic links before erasing any
        // destination. Retained entries still point into the same slab.
        for (auto& [key,b] : index)
            for (auto& link : b.links)
                if (link.block && !link.block->generation) link={};
        std::erase_if(index,[](const auto& p){return !p.second.generation;});
        pressure=Pressure::none;
    }

    Block* get(FexMemory& mem, uint64_t pc, bool single=false) {
        const auto key=pc | (uint64_t(single)<<63);
        const auto lookup=trace_now();
        const auto it=index.find(key);
        const bool prior=it!=index.end();
        if (prior && it->second.generation==epoch) {
            it->second.reused=true;
            return &it->second;
        }
        const bool rebuilding=prior && it->second.entry;
        if (!prior && index.size()>=limits.entries) {
            if (prune) {
                std::erase_if(index,[&](const auto& p){return p.second.generation!=epoch;});
                prune=false;
            }
            if (index.size()>=limits.entries) {
                ++links.index_full;
                pressure=Pressure::index;
                return nullptr;
            }
        }
        const auto start=now();
        trace_interval("lookup",lookup,start);
        auto& b=index[key];
        b={};
        b.generation=epoch;
        Builder out;
        out.build(b,mem,pc,single,linking);
        if (trace_enabled()) {
            admission.decode(b,pc,single);
            if (cycles) Admission::cycle_traits(b,single);
        }
        if (b.edge!=Edge::service) ++misses;
        const size_t size=out.used*sizeof(uint32_t);
        const auto generated=now();
        compile_ns+=generated-start;
        trace_interval("codegen",start,generated);
        if (!b.count) {
            if (b.edge!=Edge::service) {
                trace_miss(pc,out.why,generated-start);
                if (profile) b.site=profile->decode(pc,epoch,Fetch{}.at(mem,pc));
            }
            return &b;
        }
        if (size>limits.bytes-used) {
            b={};
            ++links.slab_full;
            pressure=Pressure::slab;
            trace_miss(pc,"capacity",generated-start);
            return nullptr;
        }
        // All entries in this slab are produced by this emitter. A guest
        // never supplies ARM bytes, pointer values or a writable code alias.
        const auto before=now();
        b.entry=publish(out.code.data(),size);
        if (b.vector && b.count>1) {
            ++links.vector_plans;
            links.vector_planned+=b.count;
        }
        if (optimize && b.backedge && b.flags!=Flags::none && !single) {
            auto hint=hints.find(pc);
            if (hint!=hints.end() && hint->second.generation==epoch && hint->second.size==b.end-pc) {
                b.taken=threshold;
                ++hot.hinted;
            }
        }
        ++compiled;
        links.recompiled+=rebuilding;
        const auto end=now();
        publish_ns+=end-before;
        trace_interval("publish",before,end);
        if (rebuilds) rebuilds->published(key, pc, b.end, generated-start + (end-before));
        return &b;
    }

    // Node addresses survive hash-table growth. An owner changes epochs
    // only with all prior readers drained. No link crosses that boundary.
    Block* resolve(FexMemory& mem, Block* from, uint64_t pc) {
        if (!linking || !from) return get(mem,pc);
        const bool dynamic=from->indirect();
        const auto slot=dynamic ? from->replace : unsigned(pc!=from->target);
        auto& link=from->links[slot];
        if (dynamic) {
            for (const auto& target : from->links) {
                if (target.pc==pc && target.block && target.block->generation==epoch) {
                    target.block->reused=true;
                    ++links.indirect_hits;
                    return target.block;
                }
            }
            ++links.indirect_misses;
        } else {
            if (link.pc==pc && link.block && link.block->generation==epoch) {
                if (link.block->entry) {
                    link.block->reused=true;
                    ++links.direct_hits;
                } else if (link.block->edge==Edge::service) ++links.direct_service_hits;
                else ++links.direct_negative_hits;
                return link.block;
            }
            ++links.direct_misses;
        }
        auto* target=get(mem,pc);
        // A fixed successor can remember the lookup even when the next
        // instruction needs the checked owner. run() still handles the
        // exact PC and validates fetch before a checked attempt. Do not
        // install a missing fetch or evict a generated indirect target.
        if (target && (target->entry || (!dynamic && target->generation==epoch && mem.text(pc)))) {
            link={pc,target};
            if (dynamic) from->replace^=1;
        }
        return target;
    }
};

Compiler::Compiler(bool linking, bool optimize) : impl(std::make_unique<Impl>(linking,optimize)) {}
Compiler::Compiler(Limits limits) : Compiler(true,false) {
    impl->limits={std::min(limits.entries,Impl::max_entries),std::min(limits.bytes,Impl::capacity)};
}
Compiler::~Compiler() = default;
bool Compiler::active() const { return impl->slab; }
const CheckedProfile* Compiler::checked_profile() const { return impl->profile.get(); }
Form compiled_form(FexMemory& memory, uint64_t pc) {
    return classify(Fetch{}.at(memory,pc));
}
const Links& Compiler::links() const { return impl->links; }
const Promotions& Compiler::promotions() const { return impl->hot; }
void Compiler::hint_register_loop(uint64_t pc, uint32_t size, uint64_t epoch) {
    if (pc && pc<limit && size && size<=15*max_insns && impl->hints.size()<4096)
        impl->hints[pc]={size,epoch};
}
std::vector<std::pair<uint64_t,uint32_t>> Compiler::completed_register_loops(uint64_t epoch) const {
    std::vector<std::pair<uint64_t,uint32_t>> out;
    if (impl->epoch==epoch && impl->hot.published)
        for (const auto& [pc,b] : impl->index)
            if (b.generation==epoch && b.tier==Tier::optimized)
                out.emplace_back(pc,static_cast<uint32_t>(b.end-pc));
    return out;
}
void Compiler::first_guest() {
    if (!started) { started=true; trace_guest(); }
}
void Compiler::checked_attempt() { ++impl->links.checked; first_guest(); }
void Compiler::checked_cost(uint64_t pc, uint64_t next, uint64_t retired, uint64_t ticks) {
    if (impl->profile) {
        auto& form=impl->profile->record(pc,retired,ticks);
        if (impl->cycles) impl->cycles->attempt(pc,next,retired,ticks,form);
        if (impl->samples) impl->samples->attempt(pc,next,impl->entries,retired);
    }
}
void Compiler::trace_boundary(bool service) {
    if (impl->cycles) impl->cycles->boundary(service);
    if (impl->samples) impl->samples->boundary();
}
void Compiler::checked_snapshot(uint64_t frame, CheckedProfile::Scale ns, bool timed) const {
    if (impl->cycles) impl->cycles->report(frame,ns,timed);
    if (impl->samples) impl->samples->report(frame);
    if (impl->profile) impl->profile->snapshot(frame,ns,timed);
}
void Compiler::checked_sites(CheckedProfile::Scale ns) const {
    if (impl->profile) impl->profile->report_sites(ns);
}

bool Compiler::run(FexMemory& mem, arm_native::Bank& bank, uint64_t stop, uint64_t service,
                   uint8_t& cancel, arm_native::ScalarRun* scalar, VectorInputs* vectors) {
    auto& s=*impl;
    if (s.profile) s.profile->select(nullptr,CheckedProfile::unknown);
    ++s.links.owner_runs;
    if (!s.slab) return true;
    // Text changes only at paused-engine boundaries. No code pointer or
    // memory grant survives this call outside the epoch-keyed index.
    if (s.epoch!=mem.text_epoch()) {
        trace_boundary(false);
        if (s.epoch) ++s.invalidations;
        // Lazily reset stale nodes before their next use. Reusing an
        // existing key counts a recompilation rather than a new block.
        s.prune=true;
        s.epoch=mem.text_epoch();
        s.reset_slab(mem);
    }
    if (!std::atomic_ref(cancel).load(std::memory_order_relaxed)) {
        if (s.pressure==Impl::Pressure::index) s.reclaim_index();
        if (s.pressure==Impl::Pressure::slab) {
            s.index.clear();
            s.reset_slab(mem);
        }
        if (s.optimizer) s.install(mem);
    }
    Block* previous=nullptr;
    const bool diagnose=trace_enabled();
    auto* grants=diagnose?s.grants.get():nullptr;
    Access access(mem, s.windows, s.access, grants);
    auto* cycles=diagnose?s.cycles.get():nullptr;
    if (cycles) cycles->owner_start(s.epoch);
    while (bank.left && bank.pc && bank.pc<limit && bank.pc!=stop && bank.pc!=service &&
           !std::atomic_ref(cancel).load(std::memory_order_relaxed)) {
        const auto pc=bank.pc;
        if (scalar && !service && access.service(bank, *scalar, stop, [this] { first_guest(); })) {
            if (cycles) cycles->scalar(pc,bank.pc);
            if (s.samples) s.samples->scalar(pc,bank.pc,s.entries);
            previous = nullptr;
            s.charges += 2;
            if (scalar->calls.pending_ret || s.epoch != mem.text_epoch()) break;
            continue;
        }
        auto* b=s.resolve(mem,previous,pc);
        if (b && b->edge==Edge::service) break;
        ++s.probes;
        // A missing source in a suffix cannot preempt the first memory
        // proof or a prior write. Stop lazily at the original reader PC.
        const bool lazy=b && b->vector.reads && b->count>1 && vectors &&
                        (b->vector.reads&~(vectors->live|bank.dirty));
        if (b && (bank.left<b->count || stop-pc<b->end-pc || service-pc<b->end-pc || lazy)) {
            if (b->vector && b->count>1) {
                ++s.links.vector_splits;
                s.links.vector_lazy+=lazy;
            }
            b=s.get(mem,pc,true);
        }
        auto checked=[&](CheckedProfile::Reason why) {
            if (s.profile) {
                if (b && !b->site) b->site=s.profile->decode(pc,s.epoch,Fetch{}.at(mem,pc));
                s.profile->select(b?b->site:nullptr,why);
            }
            return true;
        };
        if (!b || !b->entry) {
            auto* code=mem.text(pc);
            if (!code || *code==0xcc) break;
            if (b) ++s.unsupported;
            return checked(b?CheckedProfile::semantics:CheckedProfile::capacity);
        }
        if ((b->edge==Edge::indirect || b->edge==Edge::call_reg) &&
            (bank.gpr[b->target]>=limit || !bank.gpr[b->target]))
            return checked(CheckedProfile::target);
        const auto& m=b->operand;
        const bool data_operand=m.length && (!b->vector || b->vector.memory);
        const auto addr=data_operand ? m.address(bank.gpr,pc) : 0;
        if (b->vector) {
            // The checked path reports the alignment fault before any
            // page probe. No lazy source import is needed for a fault.
            if (data_operand && !m.unaligned && (addr & (m.width-1))) {
                if (grants) ++grants->vector_guard;
                ++s.denied;
                return checked(CheckedProfile::alignment);
            }
            if (!bank.lo || !bank.hi) return checked(CheckedProfile::vector);
            if (vectors) {
                vectors->request = b->vector.reads & ~(vectors->live | bank.dirty);
                if (vectors->request) return false;
            }
        }
        uint64_t operand{};
        const bool push=b->edge==Edge::call || b->edge==Edge::call_reg || b->edge==Edge::push;
        if (push || b->edge==Edge::ret || b->edge==Edge::pop) {
            const auto addr=bank.gpr[4]-(push?8:0);
            if (addr<limit && !(addr&7))
                operand=reinterpret_cast<uintptr_t>(access.resolve(addr, 8, push, GrantTrace::stack));
            else if (grants) ++grants->stack_guard;
            if (!operand) { ++s.denied; return checked(CheckedProfile::memory); }
        }
        if (b->predicate!=16) [[unlikely]] operand=integer::cond(bank.flags,b->predicate);
        uint64_t aligned_input;
        if (data_operand) {
            if (m.lea) operand=addr;
            else {
                auto* p = access.resolve(addr, m.width, m.store, b->vector?GrantTrace::vector:GrantTrace::scalar);
                if (!p) { ++s.denied; return checked(CheckedProfile::memory); }
                if ((m.compare || b->load_tail) && (addr & (m.width-1))) {
                    // LDAR requires alignment. Copy only the granted width.
                    // Both paths execute the same operand order and flag code.
                    first_guest();
                    aligned_input=0;
                    access.unaligned(p,aligned_input,m.width,false);
                    p=reinterpret_cast<uint8_t*>(&aligned_input);
                } else if (!b->vector && !m.unaligned && (addr & (m.width-1))) {
                    first_guest();
                    auto& dst=bank.gpr[m.reg];
                    if (m.opcode==0x2b) {
                        uint64_t rhs{};
                        access.unaligned(p,rhs,4,false);
                        dst=integer::add(bank.flags,dst,rhs,32,true);
                    } else {
                        access.unaligned(p,dst,m.width,m.store);
                        if (m.opcode==0x63) dst=integer::sext(dst,32);
                        else if (m.extended) {
                            // Only word sources can reach this extension path.
                            dst=m.opcode==0xbf ? integer::sext(dst,16) : uint16_t(dst);
                            if (!m.wide) dst=uint32_t(dst);
                        }
                    }
                    bank.pc = b->end;
                    --bank.left;
                    ++s.charges;
                    ++s.entries;
                    if (cycles) cycles->native(pc,bank.pc,b->traits|CycleProfile::unaligned,1,0,false,
                                               Admission::extent(*b,bank.flags));
                    previous = b;
                    continue;
                }
                operand = reinterpret_cast<uintptr_t>(p);
            }
        }
        Result result{};
        first_guest();
        const auto extra=s.linking && b->backedge ? bank.left/b->count-1 : 0;
        uint64_t left=extra;
        if (s.linking && b->empty_branch) {
            ++s.links.branch_elided;
        } else {
            left=b->entry(bank.gpr,operand,&result,extra,&cancel,bank.lo,bank.hi);
            ++s.links.invocations;
            if (b->vector.writes) {
                if (left) {
                    const auto retired=uint8_t(left);
                    bank.dirty|=uint16_t(left>>16);
                    bank.pc=pc+uint8_t(left>>8);
                    bank.left-=retired;
                    s.charges+=retired;
                    ++s.entries;
                    if (cycles) cycles->incomplete();
                    ++s.links.vector_cuts;
                    break;
                }
                bank.dirty|=b->vector.writes;
                if (b->count>1) {
                    ++s.links.vector_runs;
                    s.links.vector_instructions+=b->count;
                }
            }
        }
        if (b->load_tail) {
            if (left) {
                if (cycles) cycles->incomplete();
                bank.pc=pc+m.length;
                --bank.left;
                ++s.charges;
                ++s.entries;
                break;
            }
            ++s.links.load_tails;
            s.links.tail_instructions+=b->count-1;
        }
        if (b->edge==Edge::ret) {
            if (!result.value || result.value>=limit) {
                if (cycles) cycles->incomplete();
                return checked(CheckedProfile::target);
            }
            bank.gpr[4]+=8;
        }
        if (b->flags==Flags::logic || b->flags==Flags::imul ||
            b->flags==Flags::shift_left || b->flags==Flags::shift_right) {
            // Checked FEX and Unicorn derive SF/ZF/PF from the low half
            // and clear AF. IMUL sets CF and OF if the high half differs
            // from the sign extension of the low half.
            integer::logic(bank.flags,result.value,b->bits);
            if (b->flags==Flags::shift_left || b->flags==Flags::shift_right) {
                // The pinned engines compare the last two signs for OF,
                // including for counts greater than one.
                const auto sign=b->bits-1;
                const auto carry=b->flags==Flags::shift_left ? result.rhs>>sign : result.rhs&1;
                bank.flags|=carry | (((result.rhs^result.value)>>sign)<<11);
            } else if (b->flags==Flags::imul) {
                const auto high=result.value>>(b->bits-1) ? integer::mask(b->bits) : 0;
                if (result.rhs!=high) bank.flags|=0x801;
            }
        } else if (b->flags==Flags::sbb) {
            const uint32_t x=result.rhs>>32, y=result.rhs, v=result.value;
            integer::logic(bank.flags,v,32);
            // Equal operands give zero or -1 depending on the incoming borrow.
            bank.flags |= (x<y || (x==y && v)) | ((x^y^v)&16) |
                          (((x^y)&(x^v))>>31<<11);
        } else if (b->flags!=Flags::none) {
            const bool sub=b->flags==Flags::sub || b->flags==Flags::dec;
            const auto lhs=sub ? result.value+result.rhs : result.value-result.rhs;
            integer::add(bank.flags,lhs,result.rhs,b->bits,sub,b->flags==Flags::dec);
        }
        if (b->edge==Edge::branch && m.length) {
            if (m.compare) {
                // Keep the original observation point between the two
                // instructions. The flags commit even if the Jcc is cancelled.
                if (std::atomic_ref(cancel).load(std::memory_order_relaxed)) {
                    if (cycles) cycles->incomplete();
                    bank.pc=pc+m.length;
                    --bank.left;
                    ++s.charges;
                    ++s.entries;
                    break;
                }
                ++s.links.cmp_jcc;
            } else if (b->load_tail) {
                if (b->condition==16) ++s.links.load_jmp;
                else ++s.links.load_jcc;
            }
        }
        bank.pc=b->end;
        if (b->indirect()) bank.pc=result.value;
        if (b->edge==Edge::call || (b->edge==Edge::branch &&
            (b->condition==16 || integer::cond(bank.flags,b->condition))))
            bank.pc=b->target;
        const auto repeated=extra-left;
        const auto retired=(repeated+1)*b->count;
        bank.left-=retired;
        s.charges+=retired;
        s.entries+=repeated+1;
        s.probes+=repeated;
        s.links.direct_hits+=repeated;
        if (diagnose) [[unlikely]] {
            if (b->edge==Edge::branch && b->target<=pc)
                s.admission.visit(*b,pc,repeated+uint64_t(bank.pc==b->target),s.threshold,s.index);
            if (cycles) {
                Admission::retired(*cycles,*b,access,pc,bank,addr,repeated,!(s.linking && b->empty_branch));
            } else if (s.samples && (repeated || bank.pc<=pc)) {
                const auto kind=b->edge==Edge::ret ? Recurrence::ret :
                    b->edge==Edge::indirect ? Recurrence::indirect :
                    b->edge==Edge::branch ? Recurrence::direct : Recurrence::call;
                s.samples->native(kind,pc,bank.pc,s.entries,repeated);
            }
        }
        if (b->backedge && s.optimize && !std::atomic_ref(cancel).load(std::memory_order_relaxed))
            s.observe(*b,mem,pc,repeated+uint64_t(bank.pc==pc));
        previous=b;
    }
    return false;
}

void Compiler::report(uint64_t sequence) const {
    if (impl->rebuilds) impl->rebuilds->report(sequence);
    const auto& s=*impl;
    const auto& h=s.hot;
    std::fprintf(stderr,"ARM_COLD_HOT frame=%llu hinted=%llu queued=%llu coalesced=%llu deferred=%llu stale=%llu "
                 "declined=%llu published=%llu invocations=%llu queue_ns=%llu cpu_ns=%llu "
                 "publish_ns=%llu peak_publish_ns=%llu peak_schedule_ns=%llu bytes=%llu\n",
                 sequence,h.hinted,h.queued,h.coalesced,h.deferred,h.stale,h.declined,h.published,h.invocations,
                 h.queue_ns,h.cpu_ns,h.publish_ns,h.peak_publish_ns,h.peak_schedule_ns,h.bytes);
    const auto& a = s.access;
    if (s.grants && trace_enabled()) s.grants->report(sequence);
    std::fprintf(stderr,"ARM_COLD_SERVICES frame=%llu calls=%llu declined=%llu pending=%llu\n",
                 sequence, a.calls, a.declined, a.pending);
#ifdef PS5_ARM_MEMORY_STATS
    std::fprintf(stderr,"ARM_COLD_MEMORY frame=%llu proofs=%llu reuse=%llu slow=%llu unaligned=%llu mapping_ns=%llu\n",
                 sequence, a.proofs, a.reuse, a.slow, a.unaligned, a.mapping_ns);
#endif
    std::fprintf(stderr,"ARM_COLD frame=%llu probes=%llu entries=%llu charges=%llu misses=%llu "
                 "compiled=%llu bytes=%llu setup_ns=%llu compile_ns=%llu publish_ns=%llu "
                 "checked=%llu unsupported=%llu memory=%llu invalidations=%llu full=%llu "
                 "index_full=%llu slab_full=%llu\n",
                 sequence,s.probes,s.entries,s.charges,s.misses,s.compiled,s.bytes,s.setup_ns,
                 s.compile_ns,s.publish_ns,s.links.checked,s.unsupported,s.denied,s.invalidations,
                 s.links.index_full+s.links.slab_full,s.links.index_full,s.links.slab_full);
    const auto& l=s.links;
    if (trace_enabled()) s.admission.report(sequence);
    std::fprintf(stderr,"ARM_COLD_LINKS frame=%llu owner_runs=%llu invocations=%llu direct_hits=%llu "
                 "direct_misses=%llu indirect_hits=%llu indirect_misses=%llu checked=%llu recompiled=%llu "
                 "direct_negative_hits=%llu direct_service_hits=%llu branch_elided=%llu cmp_jcc=%llu "
                 "load_tails=%llu tail_instructions=%llu load_jcc=%llu load_jmp=%llu "
                 "vector_plans=%llu vector_planned=%llu vector_runs=%llu vector_instructions=%llu "
                 "vector_splits=%llu vector_lazy=%llu vector_cuts=%llu\n",
                 sequence,l.owner_runs,l.invocations,l.direct_hits,l.direct_misses,
                 l.indirect_hits,l.indirect_misses,l.checked,l.recompiled,
                 l.direct_negative_hits,l.direct_service_hits,l.branch_elided,l.cmp_jcc,
                 l.load_tails,l.tail_instructions,l.load_jcc,l.load_jmp,
                 l.vector_plans,l.vector_planned,l.vector_runs,l.vector_instructions,
                 l.vector_splits,l.vector_lazy,l.vector_cuts);
}
}
