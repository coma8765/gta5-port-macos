// Compare generated entries with the checked frontend and independently
// check ordinary operands against Unicorn's translated x86 instructions.
#include "arm_native.hpp"
#include "ps5/cpu.hpp"
#include "native_reference.hpp"
#include "x87_environment_checks.hpp"
#include "x87_math_checks.hpp"
#include "x87_stack_checks.hpp"
#include <cstdio>
#include <chrono>
#include <string_view>

using namespace ps5::cpu;
using namespace native_reference;
namespace {
constexpr uint64_t code = 0x100000, data = 0x200000, end = data + 4096;
struct Entry {
    std::string_view op;
    uint64_t pc;
    unsigned length, width;
    uint8_t bytes[10];
};
constexpr Entry entries[]{
#include "native_x87_state_image.hpp"
};
static_assert(std::size(entries) == 79);

struct Guest {
    x87::State fp;
    uint64_t r[16]{}, lo[16][2]{}, hi[16][2]{};
    uint32_t mxcsr{0x1f80}, flags{2};
    std::array<uint8_t,4096> page;
    bool operator==(const Guest&) const = default;
};

void transfer(uc_engine* uc, Guest& g, bool write) {
    arm_native::X87Bank bank(uc, arm_native::transfer_x87);
    static_cast<x87::State&>(bank) = g.fp;
    if (!arm_native::transfer_x87(bank, write)) throw std::runtime_error("x87 transfer");
    g.fp = bank;
    auto reg = [&](int id, void* p) { check(write ? uc_reg_write(uc,id,p) : uc_reg_read(uc,id,p)); };
    reg(UC_X86_REG_MXCSR, &g.mxcsr);
    reg(UC_X86_REG_EFLAGS, &g.flags);
    for (unsigned i = 0; i < 16; ++i) {
        reg(regs[i], &g.r[i]);
        uint64_t v[]{g.lo[i][0],g.lo[i][1],g.hi[i][0],g.hi[i][1]};
        reg(UC_X86_REG_YMM0 + i,v);
        std::memcpy(g.lo[i],v,16);
        std::memcpy(g.hi[i],v+2,16);
    }
    check(write ? uc_mem_write(uc,data,g.page.data(),4096) : uc_mem_read(uc,data,g.page.data(),4096));
}

Guest seed(const Entry& e, unsigned k) {
    Guest s;
    s.page.fill(0xa5);
    s.r[0] = 0x8012345678abcdef;
    s.r[1] = 3;
    s.r[7] = end - e.width - (e.length == 4 && e.bytes[0] != 0xc5 ? 10 : 0);
    if (k == 5) s.r[7] += e.width == 512 ? 16 : 1; // crosses next page
    if (k == 6) s.r[7] -= 1; // mapped but unaligned
    s.flags = k & 1 ? 0x8d7 : 2;
    for (unsigned i = 0; i < 16; ++i) {
        s.lo[i][0] = 101 + i;
        s.lo[i][1] = 102 + i;
        s.hi[i][0] = s.hi[i][1] = ~uint64_t(i);
    }
    s.fp.push(x87::from_int(2));
    s.fp.push(x87::from_int(4));
    if (k == 1) {
        s.fp.cw = 0xb7f;
        s.fp.set(0, {0x8000000000000001ULL, 0x3fff});
    }
    if (k == 2) s.fp.tags = 0xffff;
    if (k == 3) while (s.fp.empty(7)) s.fp.push(x87::one);
    if (k == 4) {
        s.fp.cw &= ~1;
        s.fp.raise(x87::invalid);
    }
    if (e.width) {
        auto* p = s.page.data() + 4096 - e.width;
        if (e.op == "fxrstor" || e.op == "fldenv") {
            std::memset(p,0,e.width);
            x87::write_field(p, uint16_t(0x77f));
            if (e.op == "fxrstor") {
                p[4] = 1;
                x87::store80(p+32,x87::one);
                x87::write_field(p+24,k == 7 ? 0x10000u : 0x5fa0u);
            } else x87::write_field(p+8,uint16_t(0xfffe));
        } else if (e.op.ends_with("ldmxcsr")) x87::write_field(p,k == 7 ? 0x10000u : 0x5fa0u);
        else if (e.op == "fldcw") x87::write_field(p,uint16_t(0xb7f));
        else if (e.op.starts_with("fi")) {
            std::memset(p,0,e.width);
            p[0] = 2;
        } else if (e.width == 10) x87::store80(p, {0x8000000000000001ULL,0x3fff});
        else if (e.width == 8) x87::write_field(p,2.0);
        else if (e.width == 4) x87::write_field(p,2.0f);
    }
    return s;
}

// Keep one dispatcher bank alive while checked operations change the
// underlying thread. A cached TOP or MMX tag mask would corrupt the result.
void mixed(uc_engine* u, Memory& mem, FexMemory& memory, uint8_t* page,
           arm_native::Dispatcher& dispatch, arm_native::X87Bank& bank) {
    auto find = [](std::string_view op, unsigned width) -> const Entry& {
        for (const auto& e : entries) if (e.op == op && e.width == width) return e;
        throw std::runtime_error("absent x87 fixture");
    };
    auto g = seed(find("fxsave",512),0);
    g.fp.set(0, {0x8000000000000001ULL,0x3fff});
    g.fp.cw = 0xb7f;
    g.mxcsr = 0x5fa0;
    transfer(u,g,true);
    auto native = [&](const Entry& e) {
        uint16_t dirty{};
        uint8_t cancel{};
        auto pc = e.pc;
        const auto n = dispatch.execute(dispatch.lookup(pc),memory,g.r,g.lo,g.hi,
            g.mxcsr,dirty,g.flags,pc,1,0,0,cancel,false,false,nullptr,&bank);
        if (n != 1 || pc != e.pc + e.length || bank.active ||
            dirty != (e.op == "fxrstor" ? 0xffff : 0)) throw std::runtime_error("x87 mixed dispatch");
    };
    auto checked = [&](const Entry& e) {
        if (correct_vex(u,mem,e.pc,e.length).next != e.pc + e.length)
            throw std::runtime_error("x87 mixed checked step");
    };
    native(find("fxsave",512));
    checked(find("emms",0));
    g.r[7] = data;
    native(find("fnstenv",28));
    if (x87::read_field<uint16_t>(page+8) != 0xffff) throw std::runtime_error("stale MMX tags");
    g.r[7] = end-512;
    g.mxcsr = 0x1f80;
    std::memset(g.lo,0,sizeof(g.lo));
    native(find("fxrstor",512));
    if (g.mxcsr != 0x5fa0 || g.lo[15][1] != 117 || g.hi[15][1] != ~uint64_t(15))
        throw std::runtime_error("x87 mixed vector restore");
    checked(find("fstp",10));
    uint8_t bytes[10];
    check(uc_mem_read(u,g.r[7],bytes,sizeof(bytes)));
    native(find("fnstsw",0));
    if (x87::load80(bytes) != g.fp.st() || (g.r[0] & 0x3800) != (7u << 11) || bank.cw != g.fp.cw)
        throw std::runtime_error("x87 mixed stack restore");
}

void checked_context() {
    auto cpu = unicorn();
    cpu->map(code,4096,5);
    cpu->map(data,4096,6);
    constexpr uint8_t program[]{
        0xc5,0xf8,0xae,0x17,       // vldmxcsr [rdi]
        0xdb,0x6f,16, 0xd9,0xe8,  // fld m80, fld1
        0xde,0xe9,                 // fsubp st(1)
        0x0f,0xae,0x06, 0xcc,      // fxsave [rsi], pause
        0x0f,0x77,                 // emms
        0xc5,0xf8,0xae,0x57,4,     // vldmxcsr [rdi+4]
        0x0f,0xae,0x0e,            // fxrstor [rsi]
        0xdb,0x7f,32,              // fstp m80
        0xc5,0xf8,0xae,0x5f,8,     // vstmxcsr [rdi+8]
        0xdf,0xe0, 0x9b, 0xcc      // fnstsw ax, wait
    };
    cpu->write(code,program);
    std::array<uint8_t,64> buf{};
    x87::write_field(buf.data(),0x5fa0u);
    x87::write_field(buf.data()+4,0x1f80u);
    x87::store80(buf.data()+16, {0x8000000000000001ULL,0x3fff});
    cpu->write(data,buf);
    const auto thread = cpu->create({.rip=code,.rdi=data,.rsi=data+512});
    auto run = [&](unsigned id) {
        return cpu->run(id,32,std::chrono::steady_clock::now()+std::chrono::seconds(1));
    };
    if (run(thread).reason != Reason::service || cpu->jump_state(thread).mxcsr != 0x5fa0)
        throw std::runtime_error("x87 save at service");
    const auto out = run(thread);
    cpu->read(data,buf);
    if (out.reason != Reason::service || uint16_t(out.state.rax) ||
        x87::read_field<uint32_t>(buf.data()+8) != 0x5fa0 ||
        x87::load80(buf.data()+32) != x87::Value{1ull << 63,0x3fc0})
        throw std::runtime_error("x87 restore at service");

    constexpr uint8_t pending[]{0xd9,0x2f, 0xd9,0xee, 0xd9,0xee, 0xde,0xf9, 0x9b, 0xcc};
    cpu->write(code+128,pending);
    cpu->write(data,std::array<uint8_t,2>{0x7e,0x03});
    const auto wait = run(cpu->create({.rip=code+128,.rdi=data}));
    if (wait.reason != Reason::fault || wait.state.rip != code+136 || wait.detail != "x87_pending_exception")
        throw std::runtime_error("WAIT exception boundary");

    // Only the final 16 software-owned bytes cross the page. Checking just
    // the actual payload would incorrectly permit this FXSAVE.
    cpu->map(end,4096,4);
    constexpr uint8_t save[]{0x0f,0xae,0x07,0xcc};
    cpu->write(code+256,save);
    std::array<uint8_t,496> guard;
    guard.fill(0xaa);
    cpu->write(end-guard.size(),guard);
    const auto fault = run(cpu->create({.rip=code+256,.rdi=end-guard.size()}));
    auto received = guard;
    cpu->read(end-guard.size(),received);
    if (fault.reason != Reason::fault || fault.state.rip != code+256 || fault.fault_address != end ||
        fault.detail != "write_protected" || guard != received)
        throw std::runtime_error("FXSAVE split protection");
}

// Raw Unicorn's environment metadata and reserved save bytes differ from
// the documented layout. The independent layout checks cover those fields.
void independent(uc_engine* u, const Entry& e, Guest actual, const Guest& expected) {
    transfer(u,actual,true);
    check(uc_emu_start(u,e.pc,0,0,1));
    transfer(u,actual,false);
    actual.fp.ip = expected.fp.ip;
    actual.fp.dp = expected.fp.dp;
    actual.fp.fop = expected.fp.fop;
    if (e.op == "fxsave" || e.op == "fnstenv") {
        auto* p = actual.page.data() + 4096 - e.width;
        const auto* q = expected.page.data() + 4096 - e.width;
        if (e.op == "fxsave") {
            std::memcpy(p+5,q+5,19); // reserved byte, pointers and opcode
            std::memcpy(p+28,q+28,4); // model-specific MXCSR_MASK
            for (unsigned i = 0; i < 8; ++i) std::memcpy(p+42+16*i,q+42+16*i,6);
        } else {
            for (unsigned i : {2,6,10}) std::memcpy(p+i,q+i,2);
            std::memcpy(p+12,q+12,16);
        }
    }
    if (actual != expected) {
        std::fprintf(stderr,"raw %s sw=%x/%x tags=%x/%x flags=%x/%x mem=%d fp=%d\n",
                     e.op.data(),actual.fp.sw,expected.fp.sw,actual.fp.tags,expected.fp.tags,
                     actual.flags,expected.flags,actual.page==expected.page,actual.fp==expected.fp);
        throw std::runtime_error("x87 independent reference");
    }
}
}

int main() try {
    check_x87_math();
    check_x87_stack();
    check_x87_environment();
    checked_context();
    uc_engine* u{};
    check(uc_open(UC_ARCH_X86, UC_MODE_64, &u));
    check(uc_mem_map(u,code,4096,5));
    check(uc_mem_map(u,data,4096,3));
    Memory mem{u,data,4096};
    FexMemory memory;
    auto* text = memory.map(code,4096,5);
    auto* page = memory.map(data,4096,6);
    for (const auto& e : entries) std::memcpy(text+(e.pc-code),e.bytes,e.length);
    check(uc_mem_write(u,code,text,4096));
    arm_native::Dispatcher dispatch;
    arm_native::X87Bank bank(u,arm_native::transfer_x87);
    mixed(u,mem,memory,page,dispatch,bank);
    unsigned accepted{}, refused{};
    for (const auto& e : entries) {
        auto block = dispatch.lookup(e.pc);
        if (!block || dispatch.lookup(e.pc+e.length)) throw std::runtime_error("x87 boundary");
        for (unsigned k = 0; k < 8; ++k) {
            if (k == 5 && !e.width) continue;
            if (k == 6 && e.width != 512) continue;
            if (k == 7 && !e.op.ends_with("ldmxcsr") && e.op != "fxrstor") continue;
            auto input = seed(e,k);
            transfer(u,input,true);
            const auto result = correct_vex(u,mem,e.pc,e.length);
            Guest expected{};
            transfer(u,expected,false);
            const bool pending = k == 4 && !e.op.starts_with("fn") && !e.op.starts_with("fxs") &&
                                 e.op != "fxrstor" && !e.op.ends_with("mxcsr");
            const bool decline = pending || k >= 5;
            if ((decline && (!result.detail || result.next || expected != input)) ||
                (!decline && result.next != e.pc + e.length) ||
                (k == 5 && result.fault != end) ||
                (k == 6 && (result.fault != input.r[7] || std::string_view(result.detail) != "unaligned_fx_state")) ||
                (k == 7 && std::string_view(result.detail) != "invalid_mxcsr") ||
                (pending && std::string_view(result.detail) != "x87_pending_exception")) {
                std::fprintf(stderr,"checked %s k=%u %s\n",e.op.data(),k,result.detail ? result.detail : "");
                return 1;
            }
            if (!k) independent(u,e,input,expected);
            Guest actual = input;
            transfer(u,actual,true);
            std::memcpy(page,input.page.data(),4096);
            uint16_t dirty{};
            uint8_t cancel{};
            auto pc = e.pc;
            const auto retired = dispatch.execute(block,memory,actual.r,actual.lo,actual.hi,
                actual.mxcsr,dirty,actual.flags,pc,1,0,0,cancel,false,false,nullptr,&bank);
            if (!arm_native::transfer_x87(bank,false)) throw std::runtime_error("x87 publication");
            actual.fp = bank;
            std::memcpy(actual.page.data(),page,4096);
            if (retired != !decline || pc != (decline ? e.pc : result.next) ||
                dirty != (e.op == "fxrstor" && !decline ? 0xffff : 0) || actual != expected) {
                std::fprintf(stderr,"native %s k=%u retired=%llu\n",e.op.data(),k,retired);
                return 1;
            }
            ++(decline ? refused : accepted);
        }
    }
    check(uc_close(u));
    std::printf("x87 forms=%zu checked=%u refused=%u\n",std::size(entries),accepted,refused);
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
