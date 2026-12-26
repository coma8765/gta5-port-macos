#pragma once
#include "cpu/fex_memory.hpp"
#include "cpu/fexcore.hpp"
#include <array>
#include <cstring>
#include <stdexcept>

namespace ps5::cpu::flag_fixture {
// Exercise the real execution adapter with a paused Unicorn register
// context. Inspect EFLAGS directly, including bits invisible to LAHF.
inline void run(const std::array<uint8_t,43>& image) {
    using B = FexExecutor::Boundary;
    constexpr uint64_t code = 0x1700000, add = code+36, ret = code+38, trap = code+18;
    constexpr uint64_t sp = code+8192, branch = code+128, sub = code+144;
    constexpr uint32_t mask = 0x8d5;
    auto check = [](bool ok, const char* what) { if (!ok) throw std::runtime_error(what); };
    uc_engine* raw{};
    check(uc_open(UC_ARCH_X86, UC_MODE_64, &raw) == UC_ERR_OK,"flags context");
    std::unique_ptr<uc_engine, decltype(&uc_close)> uc(raw, uc_close);
    FexMemory memory;
    auto* text = memory.map(code,4096,5);
    std::memcpy(text,image.data(),image.size());
    constexpr uint8_t jc[]{0x72,2,0xcc,0xcc,0xcc}; // FEX consumes native CF
    constexpr uint8_t dec[]{0x83,0xe8,1,0xcc};     // FEX changes all arithmetic flags
    // SUB eax,1 followed by a short jump from +101 to +28 (MOV/RET).
    constexpr uint8_t bridge[]{0x83,0xe8,1,0xeb,0xb7};
    std::memcpy(text+96,bridge,sizeof(bridge));
    // One JIT instruction immediately before a compiled CALL. The
    // translator may chain a second JIT jump past a native entry.
    auto* preceding = memory.map(code-4096,4096,5);
    std::memcpy(preceding+4093,dec,3);
    std::memcpy(text+128,jc,sizeof(jc));
    std::memcpy(text+144,dec,sizeof(dec));
    auto* stack = memory.map(sp,4096,6);
    FexExecutor executor(memory,false);
    executor.enable_lazy_state();
    auto flags = [&] {
        uint32_t value{};
        check(uc_reg_read(raw,UC_X86_REG_EFLAGS,&value) == UC_ERR_OK,"read flags");
        return value;
    };
    auto setup = [&](uint32_t seed, uint64_t a, uint64_t target, uint64_t rsp = code+8192) {
        executor.materialize(raw);
        const uint64_t one = 1, zero = 0;
        std::memcpy(stack,&target,8);
        check(uc_reg_write(raw,UC_X86_REG_RIP,&add) == UC_ERR_OK &&
              uc_reg_write(raw,UC_X86_REG_RSP,&rsp) == UC_ERR_OK &&
              uc_reg_write(raw,UC_X86_REG_RAX,&a) == UC_ERR_OK &&
              uc_reg_write(raw,UC_X86_REG_RDX,&one) == UC_ERR_OK &&
              uc_reg_write(raw,UC_X86_REG_RSI,&zero) == UC_ERR_OK &&
              uc_reg_write(raw,UC_X86_REG_EFLAGS,&seed) == UC_ERR_OK,"flags seed");
        return flags();
    };
    auto step = [&](B expected, uint64_t budget, uint64_t used, uint64_t pc, uint32_t word,
                    uint64_t stop = 0, uint8_t cancelled = 0) {
        FexExecutor::Run request{0,budget,stop,0,cancelled,
                                 std::chrono::steady_clock::time_point::max(),false,true};
        executor.begin();
        const auto result = executor.dispatch(raw,request);
        executor.end(budget-request.remaining,result == B::budget);
        check(result == expected && request.remaining == budget-used && request.pc == pc,
              "flags boundary or charge");
        uint64_t saved{};
        check(uc_reg_read(raw,UC_X86_REG_RIP,&saved) == UC_ERR_OK && saved == pc,"flags saved PC");
        check(flags() == word,"flags mismatch");
    };
    for (uint32_t seed : {2u,0x202u,0xcd7u,0xed7u}) {
        const auto before = setup(seed,0xffffffff,trap);
        step(B::budget,0,0,add,before);
        step(B::stop,8,0,add,before,add);
        step(B::cancelled,8,0,add,before,0,1);
        const auto carry = (before & ~mask) | 0x55;
        // The entire ADD/RET block fits, so the native prefix alone
        // must produce the carry on a budget exit before the trap.
        step(B::budget,2,2,trap,carry);
        setup(seed,0xffffffff,trap);
        // Neither a one-charge budget nor an interior stop can enter
        // this two-instruction block. These exercise the JIT handoff.
        step(B::budget,1,1,ret,carry);
        step(B::service,8,2,trap+1,carry);
        executor.materialize(raw);
        check(flags() == carry,"spill changed flags");
        setup(seed,0x7fffffff,trap);
        step(B::service,8,3,trap+1,(before & ~mask) | 0x894);
        setup(seed,15,trap);
        step(B::stop,8,1,ret,(before & ~mask) | 0x10,ret);
    }
    executor.frame(1);
    // Unmapped RET after the ADD. A repeated refusal has zero progress.
    const auto initial = setup(0x402,0xffffffff,trap,0);
    const auto carry = (initial & ~mask) | 0x55;
    step(B::fallback,8,1,ret,carry);
    step(B::fallback,8,0,ret,carry);
    // Load fault on the very first instruction of a compiled block.
    constexpr uint64_t load = code+21;
    check(uc_reg_write(raw,UC_X86_REG_RIP,&load) == UC_ERR_OK,"fault entry");
    step(B::fallback,8,0,load,carry);
    executor.frame(2);
    setup(0x402,0xffffffff,branch);
    step(B::service,8,4,branch+5,carry);
    setup(0x402,15,branch);
    step(B::service,8,4,branch+3,(initial & ~mask) | 0x10);
    setup(0x402,0xffffffff,sub);
    step(B::service,8,4,sub+4,(initial & ~mask) | 0x95);
    executor.frame(3);
    // ARM ADD sets carry, the JIT sets different arithmetic flags,
    // then MOV and RET must preserve them through service export.
    setup(0x402,0xffffffff,code+96);
    const uint64_t output = sp+64;
    std::memcpy(stack+8,&trap,8);
    check(uc_reg_write(raw,UC_X86_REG_RDI,&output) == UC_ERR_OK,"bridge output");
    step(B::service,8,7,trap+1,(initial & ~mask) | 0x95);
    uint32_t stored{};
    std::memcpy(&stored,stack+64,4);
    check(stored == 0xffffffffu,"bridge value");
    executor.frame(4);
    // The first bridge instruction gets one charge. This time there
    // is no JIT jump. The native CALL must preserve the SUB flags.
    setup(0x402,0xffffffff,code-3);
    step(B::budget,4,4,code+21,(initial & ~mask) | 0x95);
    uint64_t pushed{};
    std::memcpy(&pushed,stack,8);
    check(pushed == code+5,"native return address");
    executor.frame(5);
}
}
