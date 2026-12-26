#include "fex_invert.hpp"
#include "instruction_pattern.hpp"
#include <unicorn/unicorn.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>

using namespace ps5::cpu;

namespace {
constexpr uint64_t ram = 0x180000000ULL, page = 4096, sp = ram + 1024;
constexpr uint64_t input = ram + page, output = ram + 2*page;
constexpr uint64_t entry = ram - 10*page;
constexpr uint32_t arithmetic = 0x8d5;
constexpr int ids[] = {
    UC_X86_REG_RAX, UC_X86_REG_RCX, UC_X86_REG_RDX, UC_X86_REG_RBX,
    UC_X86_REG_RSP, UC_X86_REG_RBP, UC_X86_REG_RSI, UC_X86_REG_RDI,
    UC_X86_REG_R8, UC_X86_REG_R9, UC_X86_REG_R10, UC_X86_REG_R11,
    UC_X86_REG_R12, UC_X86_REG_R13, UC_X86_REG_R14, UC_X86_REG_R15,
};
using Registers = std::array<uint64_t, 16>;
using Pages = std::array<uint8_t, 3*page>;
void check(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}
void checked(uc_err error) {
    if (error != UC_ERR_OK) throw std::runtime_error(uc_strerror(error));
}

// Independent synthetic copy fixture in the style of tests/cpu/complement_copy.cpp.
auto fixture(uint64_t pc, uint64_t base, int32_t bound, int8_t slot) {
    Pattern<67> p;
    const uint8_t i = slot, pointer = slot + 4;
    p.emit({0x48,0x63,0x44,0x24,i,0x48,0x3d});
    p.word(bound);
    p.emit({0x0f,0x83}); p.branch(67);
    p.emit({0x48,0x8b,0x44,0x24,pointer,0x48,0x63,0x4c,0x24,i});
    p.emit({0x0f,0xb6,0x04,0x08,0x83,0xf0,0xff,0x88,0xc2});
    p.emit({0x48,0x63,0x4c,0x24,i,0x48,0x8d,0x05});
    const int64_t disp = int64_t(base) - int64_t(pc + p.cursor + 4);
    check(disp >= INT32_MIN && disp <= INT32_MAX, "fixture displacement");
    p.word(int32_t(disp));
    p.emit({0x88,0x14,0x08,0x8b,0x44,0x24,i,0x83,0xc0,1,0x89,0x44,0x24,i,0xe9});
    p.branch(0);
    check(p.cursor == p.code.size(), "fixture width");
    return p.code;
}

void prefixes(uint64_t pc, unsigned first, int32_t bound, int8_t slot, uint32_t flags,
              unsigned src_off, unsigned dst_off, unsigned budget) {
    const auto code = fixture(pc, output + dst_off - first, bound, slot);
    uc_engine* uc{};
    checked(uc_open(UC_ARCH_X86, UC_MODE_64, &uc));
    std::unique_ptr<uc_engine, decltype(&uc_close)> owner(uc, uc_close);
    checked(uc_mem_map(uc, pc, page, UC_PROT_READ | UC_PROT_EXEC));
    checked(uc_mem_write(uc, pc, code.data(), code.size()));
    checked(uc_mem_map(uc, ram, sizeof(Pages), UC_PROT_READ | UC_PROT_WRITE));
    FexMemory memory;
    auto* data = memory.map(ram, sizeof(Pages), 6);
    Pages seed{}, expected{};
    seed.fill(0x5a);
    for (unsigned j = 0; j < page; ++j) seed[page+j] = uint8_t(37*j);
    const uint64_t src = input + src_off - first;
    std::memcpy(seed.data() + (sp-ram) + slot, &first, 4);
    std::memcpy(seed.data() + (sp-ram) + slot + 4, &src, 8);
    const unsigned count = std::min({68u, budget/15, unsigned(bound)-first, 4096-src_off, 4096-dst_off});
    check(count > 0, "bad fixture");
    for (unsigned n = 0; n <= 15*count; ++n) {
        const auto where = " first=" + std::to_string(first) + " prefix=" + std::to_string(n);
        Registers regs{};
        for (unsigned k = 0; k < 16; ++k) {
            regs[k] = k == 4 ? sp : 0x1234f00dbeef0aceULL + k;
            checked(uc_reg_write(uc, ids[k], &regs[k]));
        }
        checked(uc_reg_write(uc, UC_X86_REG_RIP, &pc));
        checked(uc_reg_write(uc, UC_X86_REG_EFLAGS, &flags));
        checked(uc_mem_write(uc, ram, seed.data(), seed.size()));
        if (n) checked(uc_emu_start(uc, pc, pc+code.size(), 0, n));
        std::memcpy(data, seed.data(), seed.size());
        const auto plan = invert::plan(memory, code.data(), pc, regs.data(), budget);
        check(plan.count == count, "plan length" + where);
        unsigned polls = 0;
        const auto result = invert::execute(plan, regs.data(), [&] { return polls++ == n; });
        check(result.retired == n && result.cancelled == (n < 15*count), "retirement" + where);
        check(polls == n + (n < 15*count), "poll count" + where);
        uint64_t rip{};
        checked(uc_reg_read(uc, UC_X86_REG_RIP, &rip));
        check(pc + result.advance == rip, "RIP" + where);
        for (unsigned k = 0; k < 16; ++k) {
            uint64_t value{};
            checked(uc_reg_read(uc, ids[k], &value));
            check(regs[k] == value, "GPR " + std::to_string(k) + where);
        }
        uint32_t reference{};
        checked(uc_reg_read(uc, UC_X86_REG_EFLAGS, &reference));
        const auto actual = n < 2 ? flags : (flags & ~arithmetic) | result.flags;
        check(actual == reference, "EFLAGS" + where);
        checked(uc_mem_read(uc, ram, expected.data(), expected.size()));
        check(!std::memcmp(data, expected.data(), expected.size()), "all RAM" + where);
    }
}

void guards() {
    const auto code = fixture(entry, output, 257, -28);
    check(invert::match(code.data()), "recognition");
    for (unsigned i = 0; i < code.size(); ++i) {
        // Only the immediate limit and RIP-relative address are independent variables.
        if ((i >= 7 && i < 11) || (i >= 44 && i < 48)) continue;
        auto changed = code;
        changed[i] ^= 1;
        check(!invert::match(changed.data()), "unchecked instruction byte " + std::to_string(i));
    }
    FexMemory memory;
    auto* data = memory.map(ram, sizeof(Pages), 6);
    Registers regs{};
    regs[4] = sp;
    auto put = [&](int32_t index, uint64_t src) {
        std::memcpy(data + (sp-ram) - 28, &index, 4);
        std::memcpy(data + (sp-ram) - 24, &src, 8);
    };
    auto plan = [&](unsigned budget, uint64_t dst = output, uint64_t pc = entry) {
        const auto test = fixture(pc, dst, 257, -28);
        return invert::plan(memory, test.data(), pc, regs.data(), budget);
    };
    put(0,input);
    for (unsigned n = 0; n <= 1024; ++n)
        check(plan(n).count == std::min(n/15, 68u), "budget " + std::to_string(n));
    check(!plan(960, output, entry+4096-66).count, "cross-page code");
    check(!plan(960, input+63).count && !plan(960, input).count, "alias");
    check(!plan(960, sp-28).count && !plan(960, sp-24).count, "frame overlap");
    check(!plan(960, output+page).count, "unmapped destination");
    put(-1,input); check(!plan(960).count, "negative index");
    put(257,input); check(!plan(960).count, "exit edge");
    for (uint64_t base : std::array<uint64_t,5>{0,sp-24,sp-28,UINT64_MAX,1ULL<<47}) {
        put(0,base);
        check(!plan(960).count, "invalid source");
    }
    put(0,input);
    memory.protect(output, page, 4);
    check(!plan(960).count, "read-only output");
    memory.protect(output, page, 6);
    check(plan(960).count == 64, "write restored");
    memory.protect(ram, page, 4);
    check(!plan(960).count, "read-only stack");
    memory.protect(ram, page, 6);
    for (auto base : {ram, input, output}) {
        check(plan(960).count == 64, "warm translation");
        const GpuWriteRange fence{base+7, 1};
        memory.fence_gpu_pages({&fence, 1});
        check(!plan(960).count, "GPU fence");
        memory.release_gpu_pages();
    }
}
}

int main() {
    guards();
    prefixes(entry, 0, 129, -28, 2, 0, 1, 1024);
    prefixes(ram + 33*page, 249, 333, -44, 0xed7, 4032, 4027, 960);
    prefixes(entry, INT32_MAX-64, INT32_MAX, -28, 0x247, 37, 4032, 960);
    prefixes(entry, 17, 22, -28, 2, 248, 19, 1024);
    prefixes(entry, 11, 1000, -28, 2, 4093, 3888, 1024);
    prefixes(entry, 14, 1000, -28, 2, 100, 4095, 1024);
    prefixes(entry, 9, 1000, -28, 2, 220, 220, 89);
}
