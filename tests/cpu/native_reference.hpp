#pragma once
#include "vex.hpp"

namespace native_reference {
using ps5::cpu::CopyResult;
using ps5::cpu::correct_vex;
constexpr int regs[] = {
    UC_X86_REG_RAX, UC_X86_REG_RCX, UC_X86_REG_RDX, UC_X86_REG_RBX,
    UC_X86_REG_RSP, UC_X86_REG_RBP, UC_X86_REG_RSI, UC_X86_REG_RDI,
    UC_X86_REG_R8, UC_X86_REG_R9, UC_X86_REG_R10, UC_X86_REG_R11,
    UC_X86_REG_R12, UC_X86_REG_R13, UC_X86_REG_R14, UC_X86_REG_R15
};
inline void check(uc_err e) { if (e) throw std::runtime_error(uc_strerror(e)); }
// A failed native grant must retry at the same guest instruction.
// Run that retry separately, after comparing the unmodified native state.
inline void legacy_fault(uc_engine* u, uint64_t pc, uint64_t rdi, uint64_t page, bool store, bool denied) {
    check(uc_reg_write(u,UC_X86_REG_RDI,&rdi));
    if (denied) check(uc_mem_protect(u,page,4096,store ? UC_PROT_READ : UC_PROT_NONE));
    const auto result = uc_emu_start(u,pc,0,0,1);
    if (denied) check(uc_mem_protect(u,page,4096,UC_PROT_READ | UC_PROT_WRITE));
    const auto expected = store ? (denied ? UC_ERR_WRITE_PROT : UC_ERR_WRITE_UNMAPPED)
                                : (denied ? UC_ERR_READ_PROT : UC_ERR_READ_UNMAPPED);
    uint64_t rip{};
    check(uc_reg_read(u,UC_X86_REG_RIP,&rip));
    if (result != expected || rip != pc) throw std::runtime_error("legacy memory retry");
}

struct Memory {
    uc_engine* u;
    uint64_t base, size;
    CopyResult read(uint64_t a, std::span<uint8_t> b) {
        return uc_mem_read(u,a,b.data(),b.size()) == UC_ERR_OK ? CopyResult::ok : CopyResult::unmapped;
    }
    CopyResult fetch(uint64_t a, std::span<uint8_t> b) { return read(a,b); }
    CopyResult probe_write(uint64_t a, size_t n) {
        return n <= size && a-base <= size-n ? CopyResult::ok : CopyResult::unmapped;
    }
    CopyResult write(uint64_t a, std::span<const uint8_t> b) {
        return uc_mem_write(u,a,b.data(),b.size()) == UC_ERR_OK ? CopyResult::ok : CopyResult::unmapped;
    }
    bool execute(uint64_t pc, unsigned length, uint64_t& next, bool scoped = false) {
        check(uc_reg_write(u,UC_X86_REG_RIP,&pc));
        auto step = correct_vex(u,*this,pc,length,false,scoped);
        if (step.fault || (!step.next && step.detail)) return false;
        next = step.next;
        if (!next) {
            check(uc_reg_read(u,UC_X86_REG_RIP,&next));
            if (next == pc) {
                check(uc_emu_start(u,pc,0,0,1));
                check(uc_reg_read(u,UC_X86_REG_RIP,&next));
            }
        }
        return true;
    }
};
}
