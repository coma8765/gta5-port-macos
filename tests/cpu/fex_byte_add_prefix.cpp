#include "../../src/cpu/fex_byte_add.hpp"
#include <unicorn/unicorn.h>

#include <array>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>

using namespace ps5::cpu;

namespace {
constexpr uint64_t text = 0x120000, data = 0x170000000, bp = data + 512;
constexpr unsigned arithmetic = 0x8d5; // OF SF ZF AF PF CF
constexpr int ids[] = {
    UC_X86_REG_RAX, UC_X86_REG_RCX, UC_X86_REG_RDX, UC_X86_REG_RBX,
    UC_X86_REG_RSP, UC_X86_REG_RBP, UC_X86_REG_RSI, UC_X86_REG_RDI,
    UC_X86_REG_R8, UC_X86_REG_R9, UC_X86_REG_R10, UC_X86_REG_R11,
    UC_X86_REG_R12, UC_X86_REG_R13, UC_X86_REG_R14, UC_X86_REG_R15,
};

void checked(uc_err error) {
    if (error != UC_ERR_OK) throw std::runtime_error(uc_strerror(error));
}

void trial(uint32_t first, uint32_t bound, uint32_t flags, bool same_inputs) {
    // Exercise both displacement signs, unaligned streams, and a store
    // ending exactly at the page boundary. Vary the low-byte carries.
    constexpr auto loop = byte_add::pattern(-4, 36, -120, 56, -48);
    static_assert(byte_add::cost == 304);
    if (!byte_add::matches(loop.code.data())) throw std::runtime_error("loop not recognized");
    uc_engine* uc{};
    checked(uc_open(UC_ARCH_X86, UC_MODE_64, &uc));
    std::unique_ptr<uc_engine, decltype(&uc_close)> owner(uc, uc_close);
    checked(uc_mem_map(uc, text, 4096, UC_PROT_READ | UC_PROT_EXEC));
    checked(uc_mem_write(uc, text, loop.code.data(), loop.code.size()));
    checked(uc_mem_map(uc, data, 4096, UC_PROT_READ | UC_PROT_WRITE));

    FexMemory memory;
    auto* ram = memory.map(data, 4096, 6);
    std::array<uint8_t, 4096> seed, reference;
    seed.fill(0xa5);
    auto put = [&](int offset, auto value) {
        std::memcpy(seed.data() + (bp - data) + offset, &value, sizeof(value));
    };
    put(-4, first);
    put(36, bound);
    put(-120, data + 1027 - first);
    put(56, data + (same_inputs ? 1027 : 2049) - first);
    put(-48, data + 4080 - first);
    for (unsigned j = 0; j < 16; ++j) {
        seed[1027 + j] = j * 17;
        seed[2049 + j] = j % 2 ? 256 - j * 17 : 255;
    }

    for (unsigned n = 0; n <= 304; ++n) {
        auto require = [&](bool ok, std::string what) {
            if (!ok) throw std::runtime_error(what + " first=" + std::to_string(first) +
                                              " prefix=" + std::to_string(n));
        };
        std::array<uint64_t, 16> regs;
        for (unsigned j = 0; j < regs.size(); ++j) {
            regs[j] = j == 5 ? bp : 0x12345678fedcba00ULL + j;
            checked(uc_reg_write(uc, ids[j], &regs[j]));
        }
        checked(uc_reg_write(uc, UC_X86_REG_RIP, &text));
        checked(uc_reg_write(uc, UC_X86_REG_EFLAGS, &flags));
        checked(uc_mem_write(uc, data, seed.data(), seed.size()));
        // Count zero means unlimited in Unicorn. The empty prefix is the
        // initial context, with no guest execution at all.
        if (n) checked(uc_emu_start(uc, text, text + loop.code.size(), 0, n));

        std::memcpy(ram, seed.data(), seed.size());
        unsigned polls = 0;
        const auto result = byte_add::execute(memory, loop.code.data(), regs.data(),
                                              [&] { return polls++ == n; });
        require(result.retired == n && result.cancelled == (n < 304), "retirement");
        require(polls == n + (n < 304), "poll count");
        uint64_t pc{};
        checked(uc_reg_read(uc, UC_X86_REG_RIP, &pc));
        require(text + result.advance == pc, "RIP");
        for (unsigned j = 0; j < regs.size(); ++j) {
            uint64_t expected{};
            checked(uc_reg_read(uc, ids[j], &expected));
            require(regs[j] == expected, "GPR " + std::to_string(j));
        }
        uint32_t expected{};
        checked(uc_reg_read(uc, UC_X86_REG_EFLAGS, &expected));
        const auto actual = n < 2 ? flags : (flags & ~arithmetic) | result.flags;
        require(actual == expected, "EFLAGS");
        checked(uc_mem_read(uc, data, reference.data(), reference.size()));
        require(std::memcmp(ram, reference.data(), reference.size()) == 0, "RAM");
    }
}
}

int main() {
    trial(0, 16, 0x2, false);
    trial(251, 270, 0xed7, false);
    trial(INT32_MAX - 16, INT32_MAX, 0x247, true);
}
