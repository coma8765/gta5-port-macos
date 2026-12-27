#include "ps5/cpu.hpp"
#include "../../src/cpu/aes_pattern.hpp"
#include "../../src/cpu/paeth_pattern.hpp"
#include "../../src/cpu/vector.hpp"
#include <random>
#include <cstdlib>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cfenv>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <vector>

namespace ps5::cpu {
extern thread_local unsigned deadline_polls, round_batches, fill_batches;
}

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x100000, page = 4096, data = code + page, source = 0x200000;
using Ymm = std::array<uint8_t, 32>;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

Ymm pattern(uint8_t seed) {
    Ymm bytes{};
    for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = seed + 3 * i;
    return bytes;
}

Ymm read(Engine& cpu, uint64_t address) {
    Ymm bytes{};
    cpu.read(address, bytes);
    return bytes;
}

auto program(std::initializer_list<uint8_t> bytes) {
    auto cpu = unicorn();
    cpu->map(code, page, 1); // Execute-only like the live entry module.
    cpu->write(code, {bytes.begin(), bytes.size()});
    cpu->map(data, page, 6);
    return cpu;
}

Exit run(Engine& cpu, unsigned thread, uint64_t budget = 32, uint64_t stop = 0) {
    return cpu.run(thread, budget, std::chrono::steady_clock::now() + 1s, stop);
}

#ifdef UC_X86_SCALAR_REGS
void scalar_registers() {
    uc_engine* raw{};
    check(uc_open(UC_ARCH_X86, UC_MODE_64, &raw) == UC_ERR_OK, "scalar engine");
    std::unique_ptr<uc_engine, decltype(&uc_close)> engine(raw, uc_close);
    alignas(uint64_t) const auto seed = pattern(23);
    alignas(uint64_t) const auto result = pattern(76);
    uint32_t flags = 0x1f80;
    check(uc_reg_write(raw, UC_X86_REG_YMM15, seed.data()) == UC_ERR_OK &&
          uc_reg_write(raw, UC_X86_REG_MXCSR, &flags) == UC_ERR_OK &&
          uc_reg_write(raw, UC_X86_REG_RIP, &code) == UC_ERR_OK, "scalar seed");
    Ymm a{}, b{}, c{};
    flags = 0;
    check(!uc_x86_read_scalar_regs(raw, &flags, 15, a.data(), 15, b.data(), 16, c.data()) &&
          !flags && a == Ymm{} && b == Ymm{} && c == Ymm{}, "invalid scalar source");
    check(!uc_x86_write_scalar_regs(raw, 16, result.data(), 0x1fa0, true), "invalid scalar destination");
    Ymm low{};
    std::copy_n(seed.begin(), 16, low.begin());
    check(uc_x86_read_scalar_regs(raw, &flags, 15, a.data(), 15, b.data(), 15, c.data()) &&
          flags == 0x1f80 && a == low && b == low && c == low, "aliased scalar inputs");
    uint64_t rip{};
    alignas(uint64_t) Ymm actual{};
    for (bool update : {false, true}) {
        check(uc_x86_write_scalar_regs(raw, 15, result.data(), 0x1fa0, update) &&
              uc_reg_read(raw, UC_X86_REG_YMM15, actual.data()) == UC_ERR_OK && actual == result &&
              uc_reg_read(raw, UC_X86_REG_MXCSR, &flags) == UC_ERR_OK && flags == (update ? 0x1fa0u : 0x1f80u) &&
              uc_reg_read(raw, UC_X86_REG_RIP, &rip) == UC_ERR_OK && rip == code, "scalar commit");
    }
}
#endif

// Exercise the same decoded bytes through the portable and resident paths.
void packed_differential() {
    using Words = std::array<uint32_t, 8>;
    struct Memory {
        std::array<uint8_t, 10> bytes{};
        Words operand{};
        bool denied{};
        uint64_t expected_address = code + 9;
        size_t expected_width = 16;
        unsigned reads{};
        CopyResult fetch(uint64_t, std::span<uint8_t> out) {
            std::copy_n(bytes.begin(), out.size(), out.begin());
            return CopyResult::ok;
        }
        CopyResult read(uint64_t address, std::span<uint8_t> out) {
            check(address == expected_address && out.size() == expected_width, "packed RIP operand");
            ++reads;
            if (denied) return CopyResult::protected_access;
            std::copy_n(std::bit_cast<Ymm>(operand).begin(), out.size(), out.begin());
            return CopyResult::ok;
        }
        CopyResult probe_write(uint64_t, size_t) {
            throw std::runtime_error("unexpected packed probe");
        }
        CopyResult write(uint64_t, std::span<const uint8_t>) {
            throw std::runtime_error("unexpected packed store");
        }
    } memory;
    uc_engine* raw{};
    check(uc_open(UC_ARCH_X86, UC_MODE_64, &raw) == UC_ERR_OK, "packed engine");
    std::unique_ptr<uc_engine, decltype(&uc_close)> engine(raw, uc_close);
    // Ordinary execution still delegates scalar extrema to its existing backend.
    for (uint8_t op : {0x5d, 0x5f}) for (uint8_t prefix : {0xfa, 0xfb}) {
        memory.bytes = {0xc5, prefix, op, 0xc9};
        const auto step = vector_step(raw, memory, code, 4);
        check(!step.next && !step.detail && !step.fault && !memory.reads, "ordinary scalar extrema delegate");
    }
    std::mt19937 random(42);
    for (unsigned trial = 0; trial < 64; ++trial) {
        std::array<Words, 3> initial;
        for (auto& words : initial)
            for (auto& word : words) word = random();
        if (!trial) initial[1] = {0, 1, UINT32_MAX, 0x80000000, 4, 5, 6, 7};
        initial[2][trial % 8] = initial[1][trial % 8];
        memory.operand = initial[2];
        if (trial == 0) memory.operand = {0, 1, 31, 32};
        if (trial == 1) memory.operand = {33, 255, 256, UINT32_MAX};
        auto execute = [&](bool accelerated, unsigned dst, unsigned size) {
            for (int i = 0; i < 3; ++i)
                check(uc_reg_write(raw, UC_X86_REG_YMM0 + i, initial[i].data()) == UC_ERR_OK, "packed seed");
            uint32_t flags = 0xad7, mxcsr = 0x9fc5;
            check(uc_reg_write(raw, UC_X86_REG_EFLAGS, &flags) == UC_ERR_OK &&
                  uc_reg_write(raw, UC_X86_REG_MXCSR, &mxcsr) == UC_ERR_OK, "packed flags seed");
            memory.reads = 0;
            const auto result = vector_step(raw, memory, code, size, accelerated);
            if (memory.denied) {
                check(!result.next && result.fault == memory.expected_address && result.detail &&
                      std::string_view(result.detail) == "read_protected", "packed fault");
            } else check(result.next == code + size && !result.fault, "packed step");
            check(uc_reg_read(raw, UC_X86_REG_EFLAGS, &flags) == UC_ERR_OK && flags == 0xad7 &&
                  uc_reg_read(raw, UC_X86_REG_MXCSR, &mxcsr) == UC_ERR_OK && mxcsr == 0x9fc5, "packed flags");
            Words output{};
            for (unsigned i = 0; i < 3; ++i) {
                Words words{};
                check(uc_reg_read(raw, UC_X86_REG_YMM0 + i, words.data()) == UC_ERR_OK, "packed read");
                if (i != dst || memory.denied) check(words == initial[i], "packed clobber");
                if (i == dst) output = words;
            }
            return output;
        };
        auto compare = [&](unsigned dst, unsigned size) {
            const auto reference = execute(false, dst, size);
            check(execute(true, dst, size) == reference, "packed result");
        };
        // VEX.vvvv = 1, r/m = 2. Cover both source aliases and a distinct destination.
        for (unsigned dst = 0; dst < 3; ++dst) {
            const auto modrm = uint8_t(0xc2 | dst << 3);
            for (uint8_t opcode : {0x62, 0xef, 0x76, 0xfe, 0xdb, 0xfa, 0xdf, 0xf4}) {
                memory.bytes = {0xc5, 0xf1, opcode, modrm};
                compare(dst, 4);
                if (opcode == 0x62 || opcode == 0xfa || opcode == 0xdf) continue;
                memory.bytes[1] |= 4;
                compare(dst, 4);
            }
            memory.bytes = {0xc4, 0xe2, 0x75, 0x3b, modrm};
            compare(dst, 5);
            for (uint8_t opcode : {0x3f, 0x47, 0x45}) {
                memory.bytes = {0xc4, 0xe2, 0x71, opcode, uint8_t(5 | dst << 3)};
                compare(dst, 9);
                memory.denied = true;
                compare(dst, 9);
                memory.denied = false;
            }
        }
        if (trial != 0) continue;
        // Distinguish carry within a qword from wrapping each dword independently.
        constexpr auto m = UINT32_MAX;
        initial[1] = {m, m, 0, 1, 1, 0, m, 0x80000000};
        memory.operand = initial[2] = {1, 0, 1, 2, m, m, 1, 0x80000000};
        auto wide = [&](std::initializer_list<uint8_t> prefix, int imm, size_t width,
                        Words expected, const char* name) {
            for (unsigned dst = 0; dst < 3; ++dst) {
                for (bool relative : {false, true}) {
                    auto out = std::copy(prefix.begin(), prefix.end(), memory.bytes.begin());
                    *out++ = uint8_t((relative ? 5 : 0xc2) | (dst << 3));
                    if (relative) {
                        // disp32 = -37, relative to the end including any imm8.
                        *out++ = 0xdb;
                        for (int i = 0; i < 3; ++i) *out++ = 0xff;
                    }
                    if (imm >= 0) *out++ = uint8_t(imm);
                    const auto size = unsigned(out - memory.bytes.begin());
                    memory.expected_address = code + size - 37;
                    memory.expected_width = width;
                    for (bool accelerated : {false, true}) {
                        check(execute(accelerated, dst, size) == expected &&
                              memory.reads == unsigned(relative), name);
                        if (relative) {
                            memory.denied = true;
                            execute(accelerated, dst, size);
                            check(memory.reads == 1, "packed fault read count");
                            memory.denied = false;
                        }
                    }
                }
            }
        };
        wide({0xc5, 0xf5, 0xd4}, -1, 32, {0, 0, 1, 3, 0, 0, 0, 1}, "VPADDQ carry");
        wide({0xc5, 0xf5, 0xfe}, -1, 32, {0, m, 1, 3, 0, m, 0, 0}, "VPADDD wrap");
        wide({0xc5, 0xf5, 0xfa}, -1, 32, {m - 1, m, m, m, 2, 1, m - 1, 0}, "VPSUBD wrap");
        wide({0xc5, 0xfd, 0x70}, 0x1b, 32, {2, 1, 0, 1, 0x80000000, 1, m, m}, "VPSHUFD lanes");
        wide({0xc4, 0xe3, 0xfd, 0x00}, 0x1b, 32, {1, 0x80000000, m, m, 1, 2, 1, 0}, "VPERMQ lanes");
        wide({0xc4, 0xe3, 0x75, 0x38}, 0xfe, 16, {1, 0, 1, 2, 1, 0, m, 0x80000000}, "VINSERTI128 low");
        wide({0xc4, 0xe3, 0x75, 0x38}, 0xff, 16, {m, m, 0, 1, 1, 0, 1, 2}, "VINSERTI128 high");
        wide({0xc5, 0xf5, 0xd2}, -1, 16, {m >> 1, m >> 1, 0, 0, 0, 0, m >> 1, 0x40000000},
             "VPSRLD common count ignores upper qword");
        wide({0xc5, 0xf5, 0xf2}, -1, 16, {m - 1, m - 1, 0, 2, 2, 0, m - 1, 0},
             "VPSLLD common count across halves");
        memory.operand = initial[2] = {0, 1};
        wide({0xc5, 0xf5, 0xd2}, -1, 16, {}, "VPSRLD high count bits");
        memory.operand = initial[2] = {32};
        wide({0xc5, 0xf5, 0xf2}, -1, 16, {}, "VPSLLD overshift");
        // Odd dwords are deliberately unrelated to the unsigned products.
        initial[1] = {m, 7, 0x80000000, 11, 0x80000001, 13, m, 17};
        memory.operand = initial[2] = {m, 19, 3, 23, 0x80000001, 29, 2, 31};
        wide({0xc5, 0xf1, 0xf4}, -1, 16, {1, 0xfffffffe, 0x80000000, 1},
             "VPMULUDQ XMM aliases and upper clearing");
        wide({0xc5, 0xf5, 0xf4}, -1, 32, {1, 0xfffffffe, 0x80000000, 1, 1, 0x40000001, 0xfffffffe, 1},
             "VPMULUDQ YMM even dwords");
        initial[1] = {0x80000000, 0x7fffffff, 0x80000001, 1, m, 64, 0x80000000, 0x40000000};
        memory.operand = initial[2] = {1, 31, 32, 33, 0, 3, 256, m};
        wide({0xc4, 0xe2, 0x71, 0x46}, -1, 16, {0xc0000000, 0, m, 0}, "VPSRAVD XMM signed counts");
        wide({0xc4, 0xe2, 0x75, 0x46}, -1, 32, {0xc0000000, 0, m, 0, m, 8, m, 0},
             "VPSRAVD YMM sign and overshift");
        // Variable qword counts are independent, unsigned and never masked.
        // The second lane would shift by one if the count were narrowed.
        initial[1].fill(m);
        memory.operand = initial[2] = {63, 0, 1, 1, 64, 0, 1, 0};
        wide({0xc4, 0xe2, 0xf1, 0x47}, -1, 16, {0, 0x80000000}, "VPSLLVQ XMM counts");
        wide({0xc4, 0xe2, 0xf1, 0x45}, -1, 16, {1}, "VPSRLVQ XMM counts");
        wide({0xc4, 0xe2, 0xf5, 0x47}, -1, 32, {0, 0x80000000, 0, 0, 0, 0, m - 1, m},
             "VPSLLVQ YMM counts");
        wide({0xc4, 0xe2, 0xf5, 0x45}, -1, 32, {1, 0, 0, 0, 0, 0, m, m >> 1},
             "VPSRLVQ YMM counts");
        // Full unsigned counts, including values whose low byte would act
        // as an in-range count if the implementation truncated them.
        initial[1] = {m, 0x80000001, m, 0x80000001, m, m, m, 0x12345678};
        initial[2] = {0, 1, 31, 32, 33, 256, m, 4};
        for (unsigned dst = 0; dst < 3; ++dst) {
            const auto modrm = uint8_t(0xc2 | (dst << 3));
            for (bool accelerated : {false, true}) {
                memory.bytes = {0xc4, 0xe2, 0x75, 0x47, modrm};
                check(execute(accelerated, dst, 5) == Words{m, 2, 0x80000000, 0, 0, 0, 0, 0x23456780},
                      "VPSLLVD YMM aliases and overshifts");
                memory.bytes[3] = 0x45;
                check(execute(accelerated, dst, 5) == Words{m, 0x40000000, 1, 0, 0, 0, 0, 0x01234567},
                      "VPSRLVD YMM aliases and overshifts");
            }
        }
        // Compare signed qwords, including equality and a pair where the
        // low dword order is opposite to the full qword order.
        using Signed = std::array<int64_t, 4>;
        initial[1] = std::bit_cast<Words>(Signed{INT64_MIN, -1, -9, 0x100000000});
        memory.operand = initial[2] = std::bit_cast<Words>(Signed{INT64_MAX, -2, -9, 0xffffffff});
        wide({0xc4, 0xe2, 0x71, 0x37}, -1, 16, {0, 0, m, m}, "VPCMPGTQ XMM aliases");
        wide({0xc4, 0xe2, 0xf5, 0x37}, -1, 32, {0, 0, m, m, 0, 0, m, m}, "VPCMPGTQ YMM WIG");
        const uint64_t base = data + page - 48, index = 5;
        check(uc_reg_write(raw, UC_X86_REG_RSI, &base) == UC_ERR_OK &&
              uc_reg_write(raw, UC_X86_REG_RCX, &index) == UC_ERR_OK, "VPCMPGTQ SIB seed");
        for (bool ymm : {false, true}) {
            // vpcmpgtq -24(%rsi,%rcx,8), %xmm1, %xmm1 (or YMM).
            memory.bytes = {0xc4, 0xe2, uint8_t(ymm ? 0x75 : 0x71), 0x37, 0x4c, 0xce, 0xe8};
            memory.expected_address = data + page - 32;
            memory.expected_width = ymm ? 32 : 16;
            for (bool accelerated : {false, true}) {
                memory.denied = true;
                execute(accelerated, 1, 7); // All seeded YMM registers and flags must survive.
                check(memory.reads == 1, "VPCMPGTQ SIB fault read count");
                memory.denied = false;
                check(execute(accelerated, 1, 7) == (ymm ? Words{0, 0, m, m, 0, 0, m, m} : Words{0, 0, m, m}) &&
                      memory.reads == 1, "VPCMPGTQ SIB width and upper clearing");
            }
        }
        initial[1] = {0x7fff8000, m, 0x00008000, 0x80000001, m, m, m, m};
        memory.operand = initial[2] = {0x80007fff, 0x0000ffff, 0xffff8000, 0xffff0000, m, m, m, m};
        wide({0xc5, 0xf1, 0x65}, -1, 16, {0xffff0000, 0, 0xffff0000, 0xffff}, "VPCMPGTW signed XMM");
        // Mask is XMM0, including when XMM0 is also the destination. Each
        // byte's sign bit selects its source. The low imm8 nibble is ignored.
        initial[0] = {0x80fe7f01, 0x017f80ff, 0x80808080, 0x7f7f7f7f, m, m, m, m};
        for (unsigned dst = 0; dst < 3; ++dst) {
            memory.bytes = {0xc4, 0xe3, 0x71, 0x4c, uint8_t(0xc2 | dst << 3), 0x0f};
            for (bool accelerated : {false, true})
                check(execute(accelerated, dst, 6) == Words{0x80008000, m, 0xffff8000, 0x80000001},
                      "VPBLENDVB byte mask and alias");
        }
        initial[0] = {m, 0, 0, 0x80000000, m, m, 0x80000000, 0x7fffffff};
        initial[1] = {1, 2, 3, 4, 5, 6, 7, 8};
        memory.operand = initial[2] = {11, 12, 13, 14, 15, 16, 17, 18};
        wide({0xc4, 0xe3, 0x75, 0x4b}, 0x0f, 32, {1, 2, 13, 14, 15, 16, 7, 8},
             "VBLENDVPD YMM mask and source aliases");
        // Reuse the same dwords to distinguish sign per dword from
        // sign per qword. wide checks register aliases, RIP-relative
        // memory, protected-read atomicity and preserved status flags.
        wide({0xc4, 0xe3, 0x71, 0x4a}, 0x0f, 16, {11, 2, 3, 14},
             "VBLENDVPS XMM mask alias and upper clearing");
        wide({0xc4, 0xe3, 0x75, 0x4a}, 0x0f, 32, {11, 2, 3, 14, 15, 16, 17, 8},
             "VBLENDVPS YMM dword signs and aliases");
        alignas(uint64_t) const Words high_mask{1, 0x80000000, 0xff800001, 0x7fffffff,
                                                0, 0x80000001, 0x7fc00000, m};
        check(uc_reg_write(raw, UC_X86_REG_YMM15, high_mask.data()) == UC_ERR_OK,
              "VBLENDVPS high mask seed");
        wide({0xc4, 0xe3, 0x71, 0x4a}, 0xf1, 16, {1, 12, 13, 4},
             "VBLENDVPS XMM high mask, ignored low nibble");
        wide({0xc4, 0xe3, 0x75, 0x4a}, 0xf2, 32, {1, 12, 13, 4, 5, 16, 7, 18},
             "VBLENDVPS YMM high mask, ignored low nibble");
        wide({0xc4, 0xe3, 0x79, 0x04}, 0x1b, 16, {14, 13, 12, 11},
             "VPERMILPS immediate XMM reverse and upper clearing");
        memory.expected_address = code + 9;
        memory.expected_width = 16;
    }
}

void equal_qword_compare(bool guarded) {
    using Qwords = std::array<uint64_t,4>;
    constexpr auto ones = UINT64_MAX;
    constexpr Qwords left{0,1,0x8000000000000000ull,ones}, right{0,0x100000001ull,0,ones};
    for (bool wide : {false,true}) {
        const uint8_t vex = wide ? 0x35 : 0x31;
        auto cpu = program({
            0xc5,0x7e,0x6f,0x0f,         // vmovdqu ymm9, [rdi]
            0xc5,0xfe,0x6f,0x47,32,      // vmovdqu ymm0, [rdi+32]
            0xc5,0x7e,0x6f,0x07,         // seed ymm8
            0xc4,0x62,vex,0x29,0xc0,     // vpcmpeqq v8, v9, v0
            0xc5,0x7e,0x7f,0x47,64,
            0xc4,0x62,uint8_t(vex|0x80),0x29,0x4c,0xce,0xe8, // vpcmpeqq v9, v9, [rsi+8*rcx-24]
            0xc5,0x7e,0x7f,0x4f,96,0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data,std::bit_cast<Ymm>(left));
        cpu->write(data+32,std::bit_cast<Ymm>(right));
        const auto size = wide ? 32u : 16u;
        const auto edge = data+page-size;
        const auto bytes = std::bit_cast<Ymm>(right);
        cpu->write(edge,std::span(bytes).first(size));
        auto launch = [&](uint64_t address) {
            return cpu->create({.rip=code,.rdi=data,.rsi=address-16,.rcx=5});
        };
        const auto expected = std::bit_cast<Ymm>(Qwords{ones,0,0,wide ? ones : 0});
        const auto result = run(*cpu,launch(edge));
        check(result.reason == Reason::service && read(*cpu,data+64) == expected &&
              read(*cpu,data+96) == expected,"VPCMPEQQ lanes, upper clearing or indexed memory");
        const auto fault = run(*cpu,launch(edge+1));
        check(fault.reason == Reason::fault && fault.state.rip == code+23 &&
              fault.detail == "read_unmapped" && fault.fault_address == edge+1,
              "VPCMPEQQ indexed short operand");
    }
}

void signed_qword_compare(bool guarded) {
    using Signed = std::array<int64_t, 4>;
    auto cpu = program({
        0xc5, 0xfe, 0x6f, 0x27,       // vmovdqu (%rdi), %ymm4
        0xc5, 0xfe, 0x6f, 0x47, 32,   // vmovdqu 32(%rdi), %ymm0
        0xc4, 0x62, 0x5d, 0x37, 0xc0, // vpcmpgtq %ymm0, %ymm4, %ymm8
        0xc5, 0x7e, 0x7f, 0x47, 64,
        0xc4, 0x62, 0x59, 0x37, 0x44, 0xce, 0xe8, // vpcmpgtq -24(%rsi,%rcx,8), %xmm4, %xmm8
        0xc5, 0x7e, 0x7f, 0x47, 96, 0xcc,
    });
    if (guarded) enable_native_instruction_guard(*cpu);
    constexpr auto tail = data + page - 16;
    cpu->write(data, std::bit_cast<Ymm>(Signed{0, INT64_MIN, -2, INT64_MAX}));
    cpu->write(data + 32, std::bit_cast<Ymm>(Signed{-1, 1, -2, INT64_MIN}));
    cpu->write(tail, std::bit_cast<std::array<uint8_t, 16>>(std::array<int64_t, 2>{1, INT64_MIN}));
    auto launch = [&](uint64_t address) {
        return cpu->create({.rip = code, .rdi = data, .rsi = address - 16, .rcx = 5});
    };
    const auto ok = run(*cpu, launch(tail));
    check(ok.reason == Reason::service && ok.trap_pc == code + 31 &&
          read(*cpu, data + 64) == std::bit_cast<Ymm>(Signed{-1, 0, 0, -1}) &&
          read(*cpu, data + 96) == Ymm{}, "VPCMPGTQ high register, signed lanes and upper clearing");
    const auto fault = run(*cpu, launch(tail + 1));
    check(fault.reason == Reason::fault && fault.state.rip == code + 19 &&
          fault.detail == "read_unmapped" && fault.fault_address == tail + 1, "VPCMPGTQ SIB page fault");
}

void add_qwords_xmm() {
    using Quads = std::array<uint64_t, 4>;
    for (bool guarded : {false, true}) {
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x0f,     // vmovdqu (%rdi), %ymm1
            0xc5, 0xfe, 0x6f, 0x47, 32, // vmovdqu 32(%rdi), %ymm0
            0xc5, 0xed, 0x76, 0xd2,     // poison ymm2
            0xc5, 0xf1, 0xd4, 0xd0,     // vpaddq %xmm0, %xmm1, %xmm2
            0xc5, 0xfe, 0x7f, 0x57, 64,
            0xc5, 0xed, 0x76, 0xd2,
            0xc5, 0xf1, 0xd4, 0x16,     // vpaddq (%rsi), %xmm1, %xmm2
            0xc5, 0xfe, 0x7f, 0x57, 96, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        constexpr auto tail = data + page - 16;
        cpu->write(data, std::bit_cast<Ymm>(Quads{UINT32_MAX, UINT64_MAX, 3, 4}));
        cpu->write(data + 32, std::bit_cast<Ymm>(Quads{1, 2, 5, 6}));
        cpu->write(tail, std::bit_cast<std::array<uint8_t,16>>(std::array<uint64_t,2>{2, 1}));
        const auto id = cpu->create({.rip = code, .rdi = data, .rsi = tail});
        const auto result = run(*cpu, id);
        check(result.reason == Reason::service && result.trap_pc == code + 35 &&
              read(*cpu, data + 64) == std::bit_cast<Ymm>(Quads{1ULL << 32, 1}) &&
              read(*cpu, data + 96) == std::bit_cast<Ymm>(Quads{(1ULL << 32) + 1, 0}),
              "VPADDQ XMM distinct operands, lane carry, wrap and upper clearing");
    }
}

void add_qwords_relative() {
    using Quads = std::array<uint64_t, 4>;
    for (bool guarded : {false, true}) {
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x0f,                         // vmovdqu (%rdi), %ymm1
            0xc5, 0xf5, 0xd4, 0x0d, 0xd4, 0x1f, 0x00, 0x00, // vpaddq 0x1fd4(%rip), %ymm1, %ymm1
            0xc5, 0xfe, 0x7f, 0x0f, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        const auto rhs = std::bit_cast<Ymm>(Quads{1, 1, UINT64_MAX, 2});
        cpu->write(data, std::bit_cast<Ymm>(Quads{UINT64_MAX, UINT32_MAX, 1, UINT64_MAX}));
        cpu->write(data + page - 32, rhs);
        auto thread = cpu->create({.rip = code, .rdi = data});
        const auto step = run(*cpu, thread, 2);
        check(step.reason == Reason::budget && step.state.rip == code + 12, "VPADDQ RIP boundary");
        check(run(*cpu, thread).reason == Reason::service &&
              read(*cpu, data) == std::bit_cast<Ymm>(Quads{0, 1ULL << 32, 0, 1}) &&
              read(*cpu, data + page - 32) == rhs, "VPADDQ RIP result");
    }
}

void service_stops() {
    auto cpu = program({
        0xe8, 1, 0, 0, 0, 0xcc, // call entry, then stop at the caller
        0xb8, 7, 0, 0, 0, 0xc3, // mov $7,%eax and ret
        0xf3, 0xc3, 0xc2, 8, 0});
    constexpr auto entry = code + 6, ret = code + 11, caller = code + 5, sp = data + 128;
    auto id = cpu->create({.rip = code, .rsp = sp + 8, .rax = 42});
    auto other = cpu->create({.rip = code, .rsp = sp + 64});
    auto reject = [](auto operation) {
        try { operation(); }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("accepted invalid service transition");
    };
    cpu->map(source, page, 7);
    cpu->write(source, std::array<uint8_t, 1>{0xc3});
    reject([&] { cpu->set_service_stop(id, source); });
    cpu->set_service_stop(id, entry);
    auto stopped = run(*cpu, id, 8, caller);
    check(stopped.reason == Reason::stopped && stopped.state.rip == entry &&
          stopped.state.rsp == sp && stopped.state.rax == 42, "missed service entry");
    auto sibling = run(*cpu, other, 8, caller);
    check(sibling.reason == Reason::stopped && sibling.state.rip == caller &&
          sibling.state.rax == 7, "service stop leaked across contexts");
    reject([&] { cpu->service_ret(other, entry, sp, ret, 99); });
    reject([&] { cpu->service_ret(id, entry + 1, sp, ret, 99); });
    reject([&] { cpu->service_ret(id, entry, sp + 8, ret, 99); });
    for (auto invalid : {entry + 1, ret + 1, ret + 3, source, source + page})
        reject([&] { cpu->service_ret(id, entry, sp, invalid, 99); });
    check(run(*cpu, id, 0).state.rax == 42, "rejected return modified RAX");
    cpu->service_ret(id, entry, sp, ret, 123);
    reject([&] { cpu->service_ret(id, entry, sp, ret, 99); });
    auto ready = run(*cpu, id, 0);
    check(ready.reason == Reason::budget && ready.state.rip == ret && ready.state.rsp == sp &&
          ready.state.rax == 123, "service bypassed the guest RET");
    auto returned = run(*cpu, id, 1, caller);
    check(returned.reason == Reason::stopped && returned.state.rip == caller &&
          returned.state.rsp == sp + 8 && returned.state.rax == 123, "lost primary checkpoint");

    auto fresh = cpu->create({.rip = code, .rsp = sp + 8});
    cpu->set_service_stop(fresh, entry);
    check(run(*cpu, fresh, 8).state.rip == entry, "missed cached service entry");
    cpu->set_service_stop(fresh, 0);
    reject([&] { cpu->service_ret(fresh, entry, sp, ret, 99); });
    auto cleared = run(*cpu, fresh, 8, caller);
    check(cleared.reason == Reason::stopped && cleared.state.rip == caller &&
          cleared.state.rax == 7, "service stop remained armed");
}

void expand_bytes() {
    auto cpu = program({
        0xc4, 0xe2, 0x79, 0x31, 0x46, 0xd4, // vpmovzxbd -44(%rsi), %xmm0
        0xc5, 0xfe, 0x7f, 0x07, 0xcc,
    });
    constexpr auto operand = data + page - 4;
    cpu->write(operand, std::array<uint8_t, 4>{0x80, 0, 0xff, 7});
    const auto id = cpu->create({.rip = code, .rdi = data, .rsi = operand + 44});
    check(run(*cpu, id).reason == Reason::service &&
          read(*cpu, data) == std::bit_cast<Ymm>(std::array<uint32_t, 8>{128, 0, 255, 7}),
          "VPMOVZXBD source width or zero extension");
    auto fault = run(*cpu, cpu->create({.rip = code, .rdi = data, .rsi = operand + 45}));
    check(fault.reason == Reason::fault && fault.state.rip == code &&
          fault.fault_address == operand + 1, "VPMOVZXBD cross-page fault");
}

void unpack_low() {
    // Intel SDM vol. 2, VMOVQ, VPUNPCKLDQ and VMOVLPS.
    auto cpu = program({
        0xc5, 0xfe, 0x6f, 0x07,             // vmovdqu (%rdi), %ymm0
        0xc4, 0xe1, 0xf9, 0x6e, 0xc6,       // vmovq %rsi, %xmm0
        0xc4, 0xe1, 0xf9, 0x6e, 0xca,       // vmovq %rdx, %xmm1
        0xc5, 0xfe, 0x7f, 0x47, 0x20,       // vmovdqu %ymm0, 32(%rdi)
        0xc5, 0xf9, 0x62, 0xc1,             // vpunpckldq %xmm1, %xmm0, %xmm0
        0xc5, 0xf8, 0x13, 0x47, 0x01,       // vmovlps %xmm0, 1(%rdi)
        0xc5, 0xfe, 0x7f, 0x47, 0x40, 0xcc, // vmovdqu %ymm0, 64(%rdi)
    });
    auto guard = pattern(47);
    cpu->write(data, guard);
    auto thread = cpu->create({.rip = code, .rdi = data, .rsi = 0xffffffff12345678,
                               .rdx = 0x13579bdf80000000});
    check(run(*cpu, thread).reason == Reason::service, "low dword unpack");
    using Words = std::array<uint32_t, 8>;
    const auto packed = std::bit_cast<Ymm>(Words{0x12345678, 0x80000000, 0xffffffff, 0x13579bdf});
    std::copy_n(packed.begin(), 8, guard.begin() + 1);
    check(read(*cpu, data) == guard && read(*cpu, data + 64) == packed &&
          read(*cpu, data + 32) == std::bit_cast<Ymm>(Words{0x12345678, 0xffffffff}),
          "low lanes, upper clearing or store width");
}

void interleaved() {
    auto cpu = program({
        0xc5, 0xfe, 0x6f, 0x02,                         // vmovdqu (%rdx), %ymm0
        0xc5, 0xfe, 0x7f, 0x05, 0x01, 0x10, 0x00, 0x00, // vmovdqu %ymm0, 4097(%rip)
        0xcc,
    });
    constexpr auto dest = data + 13;
    const auto first = pattern(1), second = pattern(111), guard = pattern(155);
    cpu->write(dest, guard);
    cpu->write(data + 67, first);
    cpu->write(data + 107, second);
    auto a = cpu->create({.rip = code, .rdx = data + 67});
    auto b = cpu->create({.rip = code, .rdx = data + 107});
    auto stopped = run(*cpu, a, 10, code);
    check(stopped.reason == Reason::stopped && stopped.state.rip == code && !cpu->began_execution(),
          "stop before vector dispatch");
    auto exhausted = run(*cpu, a, 1);
    check(exhausted.reason == Reason::budget && exhausted.state.rip == code + 4 &&
          cpu->began_execution(), "vector instruction budget");
    stopped = run(*cpu, b, 10, code + 4);
    check(stopped.reason == Reason::stopped && stopped.state.rip == code + 4 &&
          read(*cpu, dest) == guard, "stop before RIP-relative store");
    // Both saved threads must use their original samples after resumption.
    cpu->write(data + 67, guard);
    cpu->write(data + 107, guard);
    exhausted = run(*cpu, a, 1);
    check(exhausted.reason == Reason::budget && exhausted.state.rip == code + 12 &&
          read(*cpu, dest) == first, "thread A vector restore");
    check(run(*cpu, b, 2).reason == Reason::service && read(*cpu, dest) == second,
          "thread B vector restore");
    check(run(*cpu, a, 1).trap_pc == code + 12, "resume at INT3");
}

void aligned_xmm_load(bool guarded) {
    auto cpu = program({
        0xc5,0xfc,0x10,0x07,    // vmovups ymm0, [rdi]
        0x0f,0x28,0x47,48,      // movaps xmm0, [rdi+48]
        0xc5,0xfc,0x11,0x47,64, // vmovups [rdi+64], ymm0
        0xc5,0xfc,0x10,0x07,    // reload the full sentinel
        0xc5,0xf8,0x28,0x47,48, // vmovaps xmm0, [rdi+48]
        0xc5,0xfc,0x11,0x47,96, // vmovups [rdi+96], ymm0
        0xcc,
    });
    if (guarded) enable_native_instruction_guard(*cpu);
    const auto sentinel = pattern(7), input = pattern(102);
    cpu->write(data,sentinel);
    cpu->write(data+48,std::span(input).first(16)); // 16-byte aligned, not 32.
    const auto id = cpu->create({.rip=code,.rdi=data});
    check(run(*cpu,id,7).reason == Reason::service,"aligned XMM load dispatch");
    auto legacy = sentinel;
    std::copy_n(input.begin(),16,legacy.begin());
    check(read(*cpu,data+64) == legacy,"MOVAPS must preserve upper YMM");
    Ymm vex{};
    std::copy_n(input.begin(),16,vex.begin());
    check(read(*cpu,data+96) == vex,"VMOVAPS must clear upper YMM");

    // VEX3 load to a high register at the final aligned XMM of the page.
    auto high = program({
        0xc5,0x7c,0x10,0x07,      // vmovups ymm8, [rdi]
        0xc4,0x61,0x78,0x28,0x02, // vmovaps xmm8, [rdx]
        0xc5,0x7c,0x11,0x47,32,   // vmovups [rdi+32], ymm8
        0xcc,
    });
    if (guarded) enable_native_instruction_guard(*high);
    high->write(data,sentinel);
    constexpr auto end = data+page;
    high->write(end-16,std::span(input).first(16));
    auto start = [&](uint64_t from) { return high->create({.rip=code,.rdi=data,.rdx=from}); };
    const auto tid = start(end-16);
    const auto step = run(*high,tid,2);
    check(step.reason == Reason::budget && step.state.rip == code+9 &&
          run(*high,tid).reason == Reason::service && read(*high,data+32) == vex,
          "VMOVAPS high register, exact width or resume");
    for (auto address : {end-17,end}) {
        high->write(data+32,sentinel);
        const auto fault = run(*high,start(address));
        check(fault.reason == Reason::fault && fault.state.rip == code+4 &&
              fault.fault_address == address && read(*high,data+32) == sentinel &&
              fault.detail == (address == end ? "read_unmapped" : "unaligned_vmovaps"),
              "VMOVAPS XMM load fault");
    }
}

void displacements() {
    auto cpu = program({
        0xc5, 0xfc, 0x10, 0x4a, 0xef,                   // vmovups -17(%rdx), %ymm1
        0xc5, 0xfc, 0x11, 0x8f, 0x01, 0x01, 0x00, 0x00, // vmovups %ymm1, 257(%rdi)
        0xc5, 0xfc, 0x10, 0x82, 0xff, 0xfe, 0xff, 0xff, // vmovups -257(%rdx), %ymm0
        0xc5, 0xfc, 0x11, 0x47, 0x13,                   // vmovups %ymm0, 19(%rdi)
        0xcc,
    });
    constexpr uint64_t from = data + 300, to = data + 600;
    cpu->write(from - 17, pattern(14));
    cpu->write(from - 257, pattern(120));
    auto thread = cpu->create({.rip = code, .rdi = to, .rdx = from});
    check(run(*cpu, thread, 5).reason == Reason::service, "VMOVUPS dispatch");
    check(read(*cpu, to + 257) == pattern(14), "VMOVUPS disp8 load or disp32 store");
    check(read(*cpu, to + 19) == pattern(120), "VMOVUPS disp32 load or disp8 store");
}

void stack_vector_moves() {
    auto cpu = program({
        0xc5, 0xfe, 0x6f, 0x04, 0x24,       // vmovdqu (%rsp), %ymm0
        0xc5, 0xfc, 0x11, 0x04, 0x24,       // vmovups %ymm0, (%rsp)
        0xc5, 0xf8, 0x57, 0xc0,             // vxorps %xmm0, %xmm0, %xmm0
        0xc5, 0xfc, 0x11, 0x44, 0x24, 0x40, // vmovups %ymm0, 64(%rsp)
        0xc5, 0xfc, 0x10, 0x4c, 0x24, 0xe0, // vmovups -32(%rsp), %ymm1
        0xc5, 0xfc, 0x29, 0x4c, 0x24, 0x20, // vmovaps %ymm1, 32(%rsp)
        0xc5, 0xfc, 0x28, 0x14, 0x24,       // vmovaps (%rsp), %ymm2
        0xc5, 0xfe, 0x7f, 0x14, 0x24,       // vmovdqu %ymm2, (%rsp)
        0xcc,
    });
    constexpr auto stack = data + 128;
    const auto bits = pattern(37), other = pattern(53);
    cpu->write(stack - 32, other);
    cpu->write(stack, bits);
    cpu->write(stack + 64, bits);
    auto id = cpu->create({.rip = code, .rsp = stack});
    auto result = run(*cpu, id, 1);
    check(result.reason == Reason::budget && result.state.rip == code + 5, "stack VMOVDQU load");
    cpu->write(stack, other);
    result = run(*cpu, id, 2);
    check(result.reason == Reason::budget && result.state.rip == code + 14 &&
          read(*cpu, stack) == bits && read(*cpu, stack + 64) == bits, "stack load lost upper half");
    result = run(*cpu, id, 1);
    check(result.reason == Reason::budget && result.state.rip == code + 20 &&
          read(*cpu, stack + 64) == Ymm{}, "stack VMOVUPS did not store both zero halves");
    check(run(*cpu, id).trap_pc == code + 42 && read(*cpu, stack + 32) == other &&
          read(*cpu, stack) == bits, "stack vector round trip");
}

void wide_sib_controls() {
    auto cpu = program({
        0xc4, 0xe1, 0x7c, 0x10, 0x84, 0x8c, 0, 1, 0, 0, // vmovups 256(%rsp,%rcx,4), %ymm0
        0xc5, 0xfc, 0x29, 0xc1,                         // vmovaps %ymm0, %ymm1
        0xc5, 0xfc, 0x11, 0x0c, 0x25, 1, 0x10, 0x10, 0, // vmovups %ymm1, absolute data+1
        0xc5, 0xf5, 0x57, 0xc9,                         // vxorpd %ymm1, %ymm1, %ymm1
        0xc5, 0xfe, 0x7f, 0x4c, 0x24, 0x40,             // vmovdqu %ymm1, 64(%rsp)
        0xcc,
    });
    const auto bits = pattern(93);
    cpu->write(data + 268, bits);
    cpu->write(data + 64, bits);
    auto result = run(*cpu, cpu->create({.rip = code, .rsp = data, .rcx = 3}));
    check(result.trap_pc == code + 33 && read(*cpu, data + 1) == bits &&
          read(*cpu, data + 64) == Ymm{}, "scaled or baseless YMM move");

    auto fault = program({
        0xc5, 0xfc, 0x11, 0x44, 0x24, 0x40, // vmovups %ymm0, 64(%rsp)
        0xc5, 0xfc, 0x29, 0x04, 0x24,       // vmovaps %ymm0, (%rsp)
        0xcc,
    });
    fault->map(source, page, 6);
    fault->map(source + page, page, 4);
    const auto edge = source + page - 16;
    fault->write(edge, bits);
    result = run(*fault, fault->create({.rip = code, .rsp = edge - 64}));
    check(result.reason == Reason::fault && result.detail == "write_protected" &&
          result.fault_address == edge && result.state.rip == code && read(*fault, edge) == bits,
          "partial stack store on protected page");
    fault->write(data + 1, bits);
    result = run(*fault, fault->create({.rip = code + 6, .rsp = data + 1}));
    check(result.reason == Reason::fault && result.detail == "unaligned_vmovaps" &&
          result.fault_address == data + 1 && result.state.rip == code + 6 && read(*fault, data + 1) == bits,
          "unaligned VMOVAPS committed");
}

void indexed_single_moves() {
    auto cpu = program({
        0x48, 0x89, 0xd3,                   // mov %rdx, %rbx
        0x49, 0x89, 0xcd,                   // mov %rcx, %r13
        0xc4, 0xa1, 0x7c, 0x10, 0x04, 0x2b, // vmovups (%rbx,%r13), %ymm0
        0xc5, 0xfc, 0x11, 0x00,             // vmovups %ymm0, (%rax)
        0xcc,
    });
    constexpr auto src = data + 97, dst = data + 201, edge = source + page;
    const auto guard = pattern(16), bits = pattern(137);
    cpu->write(src, bits);
    cpu->write(dst, guard);
    auto start = [&](uint64_t from, uint64_t to) {
        return cpu->create({.rip = code, .rax = to, .rdx = from - 64, .rcx = 64});
    };
    auto id = start(src, dst);
    auto result = run(*cpu, id, 3);
    check(result.reason == Reason::budget && result.state.rip == code + 12 && read(*cpu, dst) == guard,
          "indexed VMOVUPS stopped after load");
    cpu->write(src, guard);
    result = run(*cpu, id, 1);
    check(result.reason == Reason::budget && result.state.rip == code + 16 && read(*cpu, dst) == bits,
          "indexed VMOVUPS lost bits across resume");
    check(run(*cpu, id, 1).trap_pc == code + 16, "indexed VMOVUPS skipped INT3");

    cpu->map(source, page, 6);
    cpu->write(edge - 32, bits);
    for (bool store : {false, true}) {
        constexpr auto operand = edge - 17;
        result = run(*cpu, start(store ? src : operand, store ? operand : dst));
        check(result.reason == Reason::fault && result.detail == (store ? "write_unmapped" : "read_unmapped") &&
              result.state.rip == code + (store ? 12 : 6) && result.fault_address == operand,
              "indexed VMOVUPS wrong fault or instruction");
        check(read(*cpu, edge - 32) == bits && read(*cpu, dst) == bits, "partial indexed VMOVUPS transfer");
    }
}

void unaligned_double_moves() {
    auto cpu = program({
        0x49, 0x89, 0xd7,             // mov %rdx, %r15
        0x48, 0x89, 0xfb,             // mov %rdi, %rbx
        0xc4, 0xc1, 0x7d, 0x10, 0x07, // vmovupd (%r15), %ymm0
        0xc5, 0xfd, 0x11, 0x43, 0x10, // vmovupd %ymm0, 16(%rbx)
        0xcc,
    });
    constexpr auto src = data + 3, dst = data + 101, edge = source + page;
    const auto bits = std::bit_cast<Ymm>(std::array<uint64_t, 4>{
        0x7ff0000000000001ull, 0x8000000000000000ull, 0x0123456789abcdefull, 0xfedcba9876543210ull});
    const auto guard = pattern(73);
    cpu->write(src, bits);
    cpu->write(dst, guard);
    auto thread = cpu->create({.rip = code, .rdi = dst - 16, .rdx = src});
    auto result = run(*cpu, thread, 3);
    check(result.reason == Reason::budget && result.state.rip == code + 11 && read(*cpu, dst) == guard,
          "VMOVUPD stopped after load");
    cpu->write(src, guard);
    result = run(*cpu, thread, 1);
    check(result.reason == Reason::budget && result.state.rip == code + 16 && read(*cpu, dst) == bits,
          "VMOVUPD lost bits across resume");
    check(run(*cpu, thread, 1).trap_pc == code + 16, "VMOVUPD skipped INT3");

    cpu->map(source, page, 6);
    cpu->write(edge - 32, guard);
    for (bool store : {false, true}) {
        constexpr auto operand = edge - 17;
        auto id = cpu->create({.rip = code, .rdi = (store ? operand : dst) - 16, .rdx = store ? src : operand});
        result = run(*cpu, id);
        check(result.reason == Reason::fault && result.detail == (store ? "write_unmapped" : "read_unmapped") &&
              result.state.rip == code + (store ? 11 : 6) && result.fault_address == operand,
              "VMOVUPD wrong fault or instruction");
        check(read(*cpu, edge - 32) == guard && read(*cpu, dst) == bits, "partial VMOVUPD transfer");
    }
}

void lanes() {
    auto cpu = program({
        0xc5, 0xfe, 0x6f, 0x02,       // vmovdqu (%rdx), %ymm0
        0xc5, 0xf5, 0x76, 0xc9,       // vpcmpeqd %ymm1, %ymm1, %ymm1
        0xc5, 0xfc, 0x11, 0x4f, 0x00, // vmovups %ymm1, 0(%rdi)
        0xc5, 0xf8, 0x57, 0xc0,       // vxorps %xmm0, %xmm0, %xmm0
        0xc5, 0xfc, 0x11, 0x47, 0x20, // vmovups %ymm0, 32(%rdi)
        0xc5, 0xfe, 0x6f, 0x02,       // vmovdqu (%rdx), %ymm0
        0xc5, 0xf8, 0x77,             // vzeroupper
        0xc5, 0xfc, 0x11, 0x47, 0x40, // vmovups %ymm0, 64(%rdi)
        0xc5, 0xfc, 0x11, 0x4f, 0x60, // vmovups %ymm1, 96(%rdi)
        0xcc,
    });
    auto input = pattern(4);
    Ymm ones;
    ones.fill(0xff);
    cpu->write(data + 256, input);
    cpu->write(data + 32, ones);
    auto id = cpu->create({.rip = code, .rdi = data, .rdx = data + 256});
    check(run(*cpu, id, 10).reason == Reason::service, "vector arithmetic dispatch");
    check(read(*cpu, data) == ones, "self-compare lanes");
    check(read(*cpu, data + 32) == Ymm{}, "XMM XOR must clear the entire YMM destination");
    std::fill(input.begin() + 16, input.end(), 0);
    std::fill(ones.begin() + 16, ones.end(), 0);
    check(read(*cpu, data + 64) == input && read(*cpu, data + 96) == ones,
          "VZEROUPPER low-lane preservation");
}

void boundary(bool store, unsigned suffix) {
    auto cpu = program({
        0xc5, 0xfe, 0x6f, 0x02,       // vmovdqu (%rdx), %ymm0
        0xc5, 0xfc, 0x11, 0x47, 0x01, // vmovups %ymm0, 1(%rdi)
        0xcc,
    });
    constexpr auto edge = source + page, operand = edge - 19;
    cpu->map(source, page, 6);
    if (suffix) cpu->map(edge, page, suffix);
    const auto original = pattern(123), sample = pattern(31);
    cpu->write(data, sample);
    cpu->write(operand, std::span(original).first(19));
    if (suffix) cpu->write(edge, std::span(original).last(13));
    auto id = cpu->create({.rip = code, .rdi = (store ? operand : data) - 1,
                           .rdx = store ? data : operand});
    const auto result = run(*cpu, id);
    if (suffix == 6) {
        check(result.reason == Reason::service, "valid page crossing");
        check(read(*cpu, store ? operand : data) == (store ? sample : original), "split operand");
        return;
    }
    const auto expected = store ? (suffix ? "write_protected" : "write_unmapped")
                                : (suffix ? "read_protected" : "read_unmapped");
    check(result.reason == Reason::fault && result.detail == expected &&
          result.state.rip == code + (store ? 4 : 0), "wrong vector memory fault");
    check(result.fault_address == operand, "missing fault address");
    if (!suffix) cpu->map(edge, page, 6);
    auto unchanged = original;
    if (!suffix) std::fill(unchanged.begin() + 19, unchanged.end(), 0);
    check(read(*cpu, operand) == unchanged && read(*cpu, data) == sample, "partial vector access");
    if (!store)
        check(std::bit_cast<uint32_t>(cpu->scalar_args(id)[0]) == 0, "partial load changed XMM0");
}

void low_double_store() {
    for (bool guarded : {false, true}) {
        auto cpu = program({
            0xc5,0xfe,0x6f,0x07,        // vmovdqu (%rdi), %ymm0
            0xc5,0xf9,0x13,0x47,0x21,   // vmovlpd %xmm0, 33(%rdi)
            0xcc,
        });
        auto input = pattern(71), expected = pattern(3);
        cpu->write(data, input);
        cpu->write(data+32, expected);
        if (guarded) enable_native_instruction_guard(*cpu);
        auto t = cpu->create({.rip=code,.rdi=data});
        auto exit = run(*cpu,t,1);
        check(exit.reason==Reason::budget && exit.state.rip==code+4 &&
              read(*cpu,data+32)==expected, "VMOVLPD ran before its budget");
        std::copy_n(input.begin(),8,expected.begin()+1);
        exit = run(*cpu,t,1);
        check(exit.reason==Reason::budget && exit.state.rip==code+9 &&
              read(*cpu,data+32)==expected, "VMOVLPD store extent");
    }
}

void saved_double() {
    auto cpu = program({
        0xc5, 0xfe, 0x6f, 0x4f, 0x40, // vmovdqu 64(%rdi), %ymm1
        0xc5, 0xfe, 0x6f, 0x07, 0xcc, // vmovdqu (%rdi), %ymm0 then service
        0xc5, 0xfe, 0x7f, 0x07, 0xcc, // return the complete saved register
    });
    using Lanes = std::array<uint64_t, 4>;
    Lanes first{0x8000000000000000, 0xabcd123456789abc, 0xdeadbeef, 0xcafe}; // negative zero
    const Lanes peer{0x3ff0000000000001, 0x1234, 0x5678, 0x9abc};
    cpu->write(data, std::bit_cast<Ymm>(first));
    cpu->write(data + 32, std::bit_cast<Ymm>(peer));
    cpu->write(data + 64, std::bit_cast<Ymm>(peer));
    auto a = cpu->create({.rip = code, .rdi = data});
    auto b = cpu->create({.rip = code, .rdi = data + 32});
    check(run(*cpu, a).reason == Reason::service && run(*cpu, b).reason == Reason::service,
          "double argument service traps");
    check(std::bit_cast<uint64_t>(cpu->double_arg(a)) == first[0], "double argument bits");
    check(std::bit_cast<uint64_t>(cpu->double_arg(a, 1)) == peer[0], "second scalar argument");
    first[0] = 0x7ff8000012345678; // quiet NaN with payload
    cpu->set_double_result(a, std::bit_cast<double>(first[0]));
    check(std::bit_cast<uint64_t>(cpu->double_arg(a)) == first[0] &&
          std::bit_cast<uint64_t>(cpu->double_arg(b)) == peer[0], "double saved context isolation");
    check(run(*cpu, b).reason == Reason::service && run(*cpu, a).reason == Reason::service &&
          read(*cpu, data) == std::bit_cast<Ymm>(first) && read(*cpu, data + 32) == std::bit_cast<Ymm>(peer),
          "double result or upper lanes changed on resume");
}

void scalar_moves() {
    auto cpu = program({
        0x49, 0x89, 0xd7,                   // mov %rdx, %r15
        0x48, 0x89, 0xfd,                   // mov %rdi, %rbp
        0xc5, 0xfd, 0x76, 0xc0,             // vpcmpeqd %ymm0, %ymm0, %ymm0
        0xc4, 0xc1, 0x7a, 0x7e, 0x47, 0x14, // vmovq 20(%r15), %xmm0
        0xc5, 0xfc, 0x11, 0x47, 0x00,       // vmovups %ymm0, 0(%rdi)
        0xc5, 0xf9, 0x7e, 0xc1,             // vmovd %xmm0, %ecx
        0xc4, 0xc1, 0xf9, 0x6e, 0x4f, 0x14, // vmovq 20(%r15), %xmm1 (W=1)
        0xc5, 0xf9, 0xd6, 0x4d, 0xbc,       // vmovq %xmm1, -68(%rbp)
        0xcc,
    });
    constexpr auto in = data + page - 8, out = data + 256;
    const std::array<uint8_t, 8> bytes{0x10, 0x20, 0x30, 0xff, 0x55, 0x66, 0x77, 0x88};
    cpu->write(in, bytes);
    auto marker = pattern(27);
    cpu->write(out - 76, marker);
    auto id = cpu->create({.rip = code, .rdi = out, .rdx = in - 20, .rcx = UINT64_MAX});
    auto step = run(*cpu, id, 4);
    check(step.reason == Reason::budget && step.state.rip == code + 16, "VEX3 length or budget");
    auto result = run(*cpu, id, 5);
    check(result.reason == Reason::service && result.state.rcx == 0xff302010, "VMOVD zero extension");
    Ymm expected{};
    std::copy(bytes.begin(), bytes.end(), expected.begin());
    std::copy(bytes.begin(), bytes.end(), marker.begin() + 8);
    check(read(*cpu, out) == expected, "VMOVQ load must clear remaining lanes");
    check(read(*cpu, out - 76) == marker, "VMOVQ store width or signed displacement");
}

using Words = std::array<uint32_t, 8>;
void arithmetic(std::initializer_list<uint8_t> instruction, Words expected, const char* message) {
    auto cpu = program({
        0xc5, 0xfe, 0x6f, 0x02,       // vmovdqu (%rdx), %ymm0
        0xc5, 0xfe, 0x6f, 0x4a, 0x20, // vmovdqu 32(%rdx), %ymm1
        0xc5, 0xfe, 0x6f, 0x52, 0x40, // vmovdqu 64(%rdx), %ymm2
    });
    cpu->write(code + 14, {instruction.begin(), instruction.size()});
    cpu->write(code + 14 + instruction.size(),
               std::array<uint8_t, 6>{0xc5, 0xfc, 0x11, 0x57, 0x00, 0xcc});
    cpu->write(data, std::bit_cast<Ymm>(Words{UINT32_MAX, 0x80000001, 32, 11, 1, 2, 3, 4}));
    cpu->write(data + 32, std::bit_cast<Ymm>(Words{0, 31, 32, 33, 5, 6, 7, 8}));
    cpu->write(data + 64, pattern(121));
    const auto id = cpu->create({.rip = code, .rdi = data + 128, .rdx = data});
    const auto result = run(*cpu, id, 6);
    check(result.reason == Reason::service && read(*cpu, data + 128) == std::bit_cast<Ymm>(expected),
          message);
}

void scalar_add_divide(bool guarded) {
    auto trial = [guarded](uint32_t lhs, uint32_t rhs, uint32_t expected, uint32_t status, bool dst_lhs = false,
                    bool same_source = false, uint32_t initial = 0x1f81, uint8_t opcode = 0x58) {
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x07,       // vmovdqu (%rdi),%ymm0
            0xc5, 0xfe, 0x6f, 0x4f, 0x20, // vmovdqu 32(%rdi),%ymm1
            0x0f, 0xae, 0x57, 0x40,       // ldmxcsr 64(%rdi)
            0xc5, 0xfa, opcode, uint8_t((dst_lhs ? 0xc0 : 0xc8) | !same_source), // vaddss or vdivss
            0xc5, 0xfe, 0x7f, 0x07,       // vmovdqu %ymm0,(%rdi)
            0xc5, 0xfe, 0x7f, 0x4f, 0x20, // vmovdqu %ymm1,32(%rdi)
            0x0f, 0xae, 0x5f, 0x40, 0xcc, // stmxcsr 64(%rdi) then service
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        const Words first{lhs, 11, 12, 13, 14, 15, 16, 17};
        const Words second{rhs, 21, 22, 23, 24, 25, 26, 27};
        cpu->write(data, std::bit_cast<Ymm>(first));
        cpu->write(data + 32, std::bit_cast<Ymm>(second));
        cpu->write(data + 64, std::bit_cast<Ymm>(Words{initial}));
        const auto thread = cpu->create({.rip = code, .rdi = data});
        const auto step = run(*cpu, thread, 4);
        check(step.reason == Reason::budget && step.state.rip == code + 17, "VADDSS/VDIVSS budget");
        check(run(*cpu, thread).reason == Reason::service, "VADDSS/VDIVSS resume");
        check(read(*cpu, dst_lhs ? data + 32 : data) == std::bit_cast<Ymm>(dst_lhs ? second : first),
              "VADDSS/VDIVSS changed non-destination source");
        const auto out = std::bit_cast<Words>(read(*cpu, dst_lhs ? data : data + 32));
        check(out[0] == expected, "VADDSS/VDIVSS ignored lhs");
        check(out == Words{expected, 11, 12, 13}, "VADDSS/VDIVSS source lanes or YMM upper clearing");
        check(std::bit_cast<Words>(read(*cpu, data + 64))[0] == status, "VADDSS/VDIVSS sticky flags");
    };
    trial(0x7f800000, 0xff800000, 0xffc00000, 0x1f81);
    trial(0xff812345, 0x7fc54321, 0xffc12345, 0x1f81);
    trial(1, 2, 3, 0x1f83);
    trial(0x7f7fffff, 0x7f7fffff, 0x7f800000, 0x1fa9);
    trial(0x40400000, 0x3f800000, 0x40800000, 0x1f81); // 3 + 1 = 4
    trial(0x40400000, 0x3f800000, 0x40800000, 0x1f81, true); // dirty YMM0, dst == lhs
    trial(0x3f800000, 0x0d800000, 0x3f800000, 0x1fa1); // 1 + 2^-100 rounds to 1
    trial(0x3f800000, 0x0d800000, 0x3f800000, 0x1fa1, false, false, 0x1fa1); // already inexact
    // 1 / 3 rounds upward. PE is set on the first trial and already sticky on the second.
    for (uint32_t initial : {0x1f81u, 0x1fa1u})
        trial(0x3f800000, 0x40400000, 0x3eaaaaab, 0x1fa1, false, false, initial, 0x5e);
    trial(0x3f800000, 0xbf800000, 0, 0x1f81); // exact cancellation
    trial(0x3f800000, 0x7fc00000, 0x40000000, 0x1f81, false, true); // xmm1 = xmm0 + xmm0
    trial(0x80000000, 0x3f800000, 0x80000000, 0x1f81, true, true); // all alias, negative zero
}

void scalar_double_distinct(bool guarded) {
    using Lanes = std::array<double, 4>;
    const auto lhs = std::bit_cast<Ymm>(Lanes{7.5, 11, 12, 13});
    const auto rhs = std::bit_cast<Ymm>(Lanes{2, 21, 22, 23});
    const auto dirty = std::bit_cast<Ymm>(Lanes{-4, 31, 32, 33});
    auto trial = [&](uint8_t opcode, double expected, const char* name) {
        for (bool memory : {false, true}) {
            // dst=xmm1, lhs=xmm0 for mul/add/div. Reverse them for sub.
            const bool reverse = opcode == 0x5c;
            const uint8_t vex = reverse ? 0xf3 : 0xfb;
            const uint8_t modrm = (memory ? 0x47 : 0xc2) | (reverse ? 0 : 8);
            auto cpu = program({
                0xc5, 0xfe, 0x6f, 0x07,     // ymm0 = [rdi]
                0xc5, 0xfe, 0x6f, 0x4f, 64, // ymm1 = [rdi+64]
                0xc5, 0xfe, 0x6f, 0x57, 32, // ymm2 = [rdi+32]
                0xc5, vex, opcode, modrm, uint8_t(memory ? 32 : 0x90), // disp8 or nop
                0xc5, 0xfe, 0x7f, 0x07,
                0xc5, 0xfe, 0x7f, 0x4f, 64,
                0xc5, 0xfe, 0x7f, 0x57, 96, 0xcc});
            if (guarded) enable_native_instruction_guard(*cpu);
            cpu->write(data, reverse ? dirty : lhs);
            cpu->write(data + 32, rhs);
            cpu->write(data + 64, reverse ? lhs : dirty);
            const auto id = cpu->create({.rip = code, .rdi = data});
            check(run(*cpu, id).reason == Reason::service &&
                  read(*cpu, data + (reverse ? 0 : 64)) == std::bit_cast<Ymm>(Lanes{expected, 11, 0, 0}) &&
                  read(*cpu, data + (reverse ? 64 : 0)) == lhs &&
                  read(*cpu, data + 32) == rhs && read(*cpu, data + 96) == rhs, name);
        }
    };
    trial(0x59, 15, "VMULSD distinct destination");
    trial(0x5c, 5.5, "VSUBSD distinct destination");
    trial(0x58, 9.5, "VADDSD distinct destination");
    trial(0x5e, 3.75, "VDIVSD distinct destination");
}

void scalar_double_divisor_alias(bool guarded) {
    using Lanes = std::array<uint64_t, 4>;
    auto trial = [&](double divisor, uint64_t expected, uint32_t flags) {
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x07,
            0xc5, 0xfe, 0x6f, 0x4f, 32,
            0x0f, 0xae, 0x57, 64,
            0xc5, 0xfb, 0x5e, 0xc9, // vdivsd xmm1,xmm0,xmm1
            0xc5, 0xfe, 0x7f, 0x07,
            0xc5, 0xfe, 0x7f, 0x4f, 32,
            0x0f, 0xae, 0x5f, 64, 0xcc});
        if (guarded) enable_native_instruction_guard(*cpu);
        const auto lhs = std::bit_cast<Ymm>(Lanes{std::bit_cast<uint64_t>(1.), 11, 12, 13});
        cpu->write(data, lhs);
        cpu->write(data + 32, std::bit_cast<Ymm>(Lanes{std::bit_cast<uint64_t>(divisor), 21, 22, 23}));
        cpu->write(data + 64, std::bit_cast<Ymm>(Words{0x1f81}));
        const auto id = cpu->create({.rip = code, .rdi = data});
        check(run(*cpu, id).reason == Reason::service && read(*cpu, data) == lhs &&
              read(*cpu, data + 32) == std::bit_cast<Ymm>(Lanes{expected, 11, 0, 0}),
              "VDIVSD divisor alias and upper lanes");
        check(std::bit_cast<Words>(read(*cpu, data + 64))[0] == (0x1f81 | flags), "VDIVSD sticky MXCSR");
    };
    trial(1596300209., 0x3e05864ccc006f5bull, 0x20);
    trial(0., 0x7ff0000000000000ull, 0x04);
}

void scalar_double_rhs_alias(bool guarded) {
    auto cpu = program({
        0xc5, 0xfe, 0x6f, 0x07,       // vmovdqu ymm0,[rdi]
        0xc5, 0xfe, 0x6f, 0x4f, 0x20, // vmovdqu ymm1,[rdi+32]
        0xc5, 0xfb, 0x59, 0xc9,       // vmulsd xmm1,xmm0,xmm1
        0xc5, 0xfe, 0x7f, 0x07,
        0xc5, 0xfe, 0x7f, 0x4f, 0x20, 0xcc,
    });
    if (guarded) enable_native_instruction_guard(*cpu);
    using Lanes = std::array<uint64_t, 4>;
    const Lanes lhs{std::bit_cast<uint64_t>(2.0), 11, 12, 13};
    const Lanes rhs{std::bit_cast<uint64_t>(30.5), 21, 22, 23};
    cpu->write(data, std::bit_cast<Ymm>(lhs));
    cpu->write(data + 32, std::bit_cast<Ymm>(rhs));
    const auto thread = cpu->create({.rip = code, .rdi = data});
    check(run(*cpu, thread).reason == Reason::service, "VMULSD return");
    check(read(*cpu, data) == std::bit_cast<Ymm>(lhs), "VMULSD changed lhs");
    check(std::bit_cast<Lanes>(read(*cpu, data + 32)) ==
          Lanes{std::bit_cast<uint64_t>(61.0), 11, 0, 0}, "VMULSD RHS alias and upper lanes");
}

template<class Word>
auto scalar_mode_trial(bool guarded) {
    using Lanes = std::array<Word, 32 / sizeof(Word)>;
    return [guarded](std::initializer_list<uint8_t> insn, Word a, Word b, Word c,
                     uint32_t mode, Word result, uint32_t flags,
                     const char* reject = nullptr, bool scoped = true) {
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x07,        // ymm0 = old dst (and first binary input)
            0xc5, 0xfe, 0x6f, 0x4f, 0x20, // ymm1 = second input
            0xc5, 0xfe, 0x6f, 0x57, 0x40, // ymm2 = third FMA input
            0x0f, 0xae, 0x57, 0x60,        // ldmxcsr
        });
        cpu->write(code + 18, {insn.begin(), insn.size()});
        constexpr uint8_t tail[]{0xc5,0xfe,0x7f,0x07,0xcc};
        cpu->write(code + 18 + insn.size(), tail);
        if (guarded) enable_native_instruction_guard(*cpu);
        if (scoped) enable_scoped_vdivss(*cpu);
        Lanes initial{a};
        for (size_t i = 1; i < initial.size(); ++i) initial[i] = 10 + i;
        cpu->write(data, std::bit_cast<Ymm>(initial));
        cpu->write(data + 32, std::bit_cast<Ymm>(Lanes{b}));
        cpu->write(data + 64, std::bit_cast<Ymm>(Lanes{c}));
        cpu->write(data + 96, std::bit_cast<Ymm>(Words{mode}));
        const auto id = cpu->create({.rip=code, .rdi=data});
        const auto step = run(*cpu, id);
        if (reject) {
            Word current;
            if constexpr (sizeof(Word) == 8) current = std::bit_cast<Word>(cpu->double_arg(id));
            else current = std::bit_cast<Word>(cpu->scalar_args(id)[0]);
            check(step.reason == Reason::fault && step.detail == reject && step.state.rip == code + 18 &&
                  cpu->jump_state(id).mxcsr == mode && current == a,
                  "scalar FP mode rejection");
            return;
        }
        Lanes expected{result};
        std::copy_n(initial.begin() + 1, 16 / sizeof(Word) - 1, expected.begin() + 1);
        check(step.reason == Reason::service && read(*cpu,data) == std::bit_cast<Ymm>(expected) &&
              cpu->jump_state(id).mxcsr == (mode | flags), "scalar DAZ/FTZ result and flags");
    };
}

void scoped_scalar_modes(bool guarded) {
    const auto trial = scalar_mode_trial<uint32_t>(guarded);
    constexpr uint32_t one=0x3f800000, half=0x3f000000, neg=0x80000000, tiny=0x00800000;
    trial({0xc5,0xfa,0x58,0xc1}, neg|1, neg, 0, 0x1fc0, neg, 0);
    trial({0xc5,0xfa,0x58,0xc1}, tiny, neg|(tiny+1), 0, 0x9f81, neg, 0x30);
    trial({0xc5,0xfa,0x5c,0xc1}, tiny, tiny+1, 0, 0x9fc0, neg, 0x30);
    trial({0xc5,0xfa,0x5c,0xc1}, tiny, 1, 0, 0x9fd0, tiny, 0); // prior sticky underflow
    trial({0xc5,0xfa,0x59,0xc1}, neg|1, one, 0, 0x1fc0, neg, 0);
    trial({0xc5,0xfa,0x59,0x47,0x20}, tiny, half, 0, 0x9fc0, 0, 0x30);
    trial({0xc4,0xe1,0x7a,0x59,0xc1}, 1, one, 0, 0x9f80, 0, 0x32);
    constexpr uint32_t qnan = 0x7fc00001;
    trial({0xc4,0xe1,0x7a,0x59,0xc1}, 1, qnan, 0, 0x1f80, qnan, 0);
    trial({0xc4,0xe1,0x7a,0x59,0xc1}, qnan, 1, 0, 0x1f80, qnan, 0);
    trial({0xc4,0xe2,0x71,0xa9,0xc2}, tiny, half, 1, 0x1fc0, tiny/2, 0);
    trial({0xc4,0xe2,0x71,0xbf,0xc2}, 1, tiny, half, 0x9fc0, neg, 0x30);
    trial({0xc4,0xe2,0x71,0x99,0xc2}, 1, one, 0x7f800000, 0x9fc0, 0xffc00000, 1);
    trial({0xc5,0xfa,0x5c,0xc1}, one, 1, 0, 0xbfc0, 0, 0, "unsupported_scoped_ss_mxcsr");
    trial({0xc5,0xfa,0x58,0xc1}, one, 1, 0, 0x9f40, 0, 0, "unsupported_scoped_ss_mxcsr");
    trial({0xc5,0xfa,0x5c,0xc1}, one, 1, 0, 0x9fc0, 0, 0, "unsupported_vsubss", false);
    trial({0xc4,0xe2,0x71,0xa8,0xc2}, one, 1, 0, 0x9fc0, 0, 0, "unsupported_fma_mxcsr", false);
}

void scoped_double_modes(bool guarded) {
    const auto trial = scalar_mode_trial<uint64_t>(guarded);
    constexpr uint64_t one = std::bit_cast<uint64_t>(1.0), half = std::bit_cast<uint64_t>(0.5);
    constexpr uint64_t neg = uint64_t{1} << 63, tiny = uint64_t{1} << 52;
    trial({0xc5,0xfb,0x58,0xc1}, neg|1, neg, 0, 0x1fc0, neg, 0);
    trial({0xc5,0xfb,0x5c,0xc1}, tiny, tiny+1, 0, 0x9f81, neg, 0x30);
    trial({0xc5,0xfb,0x59,0xc1}, neg|1, one, 0, 0x1fc0, neg, 0);
    trial({0xc5,0xfb,0x59,0x47,0x20}, tiny, half, 0, 0x9fc0, 0, 0x30);
    trial({0xc5,0xfb,0x5e,0xc1}, neg|tiny, std::bit_cast<uint64_t>(2.0), 0, 0x9fc0, neg, 0x30);
    trial({0xc5,0xfb,0x5e,0xc1}, one, neg|1, 0, 0x1fc0, 0xfff0000000000000ull, 4);
    trial({0xc4,0xe2,0xf1,0xa9,0xc2}, tiny, half, 1, 0x1fc0, tiny/2, 0);
    trial({0xc4,0xe2,0xf1,0xad,0xc2}, tiny, half, 0, 0x9fc0, neg, 0x30);
    trial({0xc4,0xe2,0xf1,0xad,0xc2}, tiny, one, 1, 0x9fd0, neg|tiny, 0); // prior sticky underflow
    trial({0xc4,0xe2,0xf1,0xa9,0xc2}, one, 1, 0, 0x9fc0, 0, 0, "unsupported_fma_mxcsr", false);
    trial({0xc5,0xfb,0x59,0xc1}, one, 1, 0, 0x9fc0, 0, 0, "unsupported_vmulsd", false);
    trial({0xc5,0xfb,0x58,0xc1}, one, 1, 0, 0x9fc0, 0, 0, "unsupported_double_mxcsr", false);
    for (uint32_t mode : {0xbfc0u, 0x9f40u}) {
        trial({0xc4,0xe2,0xf1,0xad,0xc2}, one, 1, 0, mode, 0, 0, "unsupported_fma_mxcsr");
        trial({0xc5,0xfb,0x59,0xc1}, one, 1, 0, mode, 0, 0, "unsupported_vmulsd");
        trial({0xc5,0xfb,0x5e,0xc1}, one, 1, 0, mode, 0, 0, "unsupported_double_mxcsr");
    }
}

void scoped_packed_modes(bool guarded) {
    constexpr uint32_t one=0x3f800000, half=0x3f000000, neg=0x80000000, tiny=0x00800000;
    for (bool wide : {false, true}) for (bool fma : {false, true}) {
        auto cpu = program({
            0xc5,0xfe,0x6f,0x07, 0xc5,0xfe,0x6f,0x4f,32,
            0x0f,0xae,0x57,96, // ldmxcsr
            0xc5,0xfe,0x6f,0x57,64,
            0xc4, uint8_t(fma ? 0xe2 : 0xe1), uint8_t((wide ? 4 : 0) | (fma ? 0x71 : 0x78)),
            uint8_t(fma ? 0xa8 : 0x59), uint8_t(fma ? 0xc2 : 0xc1),
            0xc5,0xfe,0x7f,0x07,0xcc,
        });
        // vfmadd213ps xmm0, xmm1, xmm2 or vmulps xmm0, xmm0, xmm1
        if (guarded) enable_native_instruction_guard(*cpu);
        enable_scoped_vdivss(*cpu);
        cpu->write(data, std::bit_cast<Ymm>(Words{tiny|neg, one, 1, tiny, 1, one, neg|1, tiny}));
        cpu->write(data+32, std::bit_cast<Ymm>(Words{half, one, neg|one, one, 0x7f800000, half, one, half}));
        cpu->write(data+64, std::bit_cast<Ymm>(Words{0, 1, neg, 0, 0, 0, neg, 0}));
        cpu->write(data+96, std::bit_cast<Ymm>(Words{0x9fc4}));
        const auto id = cpu->create({.rip=code, .rdi=data});
        Words expected{neg, one, neg, tiny, 0xffc00000, half, neg, 0};
        if (!wide) std::fill(expected.begin()+4, expected.end(), 0);
        check(run(*cpu, id).reason == Reason::service && read(*cpu,data) == std::bit_cast<Ymm>(expected) &&
              cpu->jump_state(id).mxcsr == (wide ? 0x9ff5u : 0x9ff4u), "scoped packed lane flags and upper clear");
    }
    Words a{tiny, one, 1}, b{neg|(tiny+1), one, neg|1}, out{};
    uint32_t status=0x9fc0;
    auto apply = [&](uint8_t op, uint8_t pp = 0) {
        return detail::packed_float(op, pp, 1, a, b, out, status, false, true, true);
    };
    check(!apply(0x58) && out[0]==neg && out[1]==0x40000000 && status==0x9ff0, "FTZ addps");
    check(!apply(0x5c) && out[0]==0x01000000 && !out[1] && status==0x9ff0, "sticky subps");
    check(!apply(0x5f) && out[2]==neg, "DAZ maxps");
    check(!apply(0xc2) && !out[2], "DAZ cmpps");
    b = {1};
    status=0x9fc0;
    check(!apply(0x5b, 2) && !out[0] && status==0x9fc0, "DAZ truncate");
    check(!apply(0x5b) && out[0]==one && status==0x9fc0, "integer source unaffected");
    check(detail::packed_float(0x59,0,0,a,b,out,status) && status==0x9fc0, "default packed MXCSR");
    status=0xbfc0;
    check(apply(0x59) && status==0xbfc0, "scoped packed non-nearest");
}

void scalar_register_merge(bool guarded) {
    for (uint8_t control : {0xf2, 0xf3}) for (uint8_t opcode : {0x10, 0x11}) {
        auto cpu = program({
            0xc5,0xfe,0x6f,0x07, 0xc5,0xfe,0x6f,0x4f,32, 0xc5,0xfe,0x6f,0x57,64,
            0xc5,control,opcode,uint8_t(opcode == 0x10 ? 0xc2 : 0xd0), // dst=0 merge=1 scalar=2
            0xc5,0xfe,0x7f,0x07,
            0xc5,control,opcode,0xd2, // dst aliases scalar
            0xc5,0xfe,0x7f,0x57,64, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data, pattern(121));
        cpu->write(data+32, std::bit_cast<Ymm>(Words{9,10,11,12,13,14,15,16}));
        cpu->write(data+64, std::bit_cast<Ymm>(Words{17,18,19,20,21,22,23,24}));
        const auto id = cpu->create({.rip=code, .rdi=data});
        const Words expected{17, control == 0xf2 ? 10u : 18u, 11, 12};
        check(run(*cpu, id).reason == Reason::service &&
              read(*cpu,data) == std::bit_cast<Ymm>(expected) &&
              read(*cpu,data+64) == std::bit_cast<Ymm>(expected),
              "VMOVSS/SD register merge and YMMH clear");
    }
}

void extract_ps(bool guarded) {
    auto cpu = program({
        0xc5,0x7e,0x6f,0x0f,              // vmovdqu ymm9, [rdi]
        0xc4,0x43,0x79,0x17,0xc9,0x82,    // vextractps r9d, xmm9, 0x82
        0xc4,0x63,0x79,0x17,0xc9,0xff,    // vextractps ecx, xmm9, 0xff
        0xc5,0x7e,0x7f,0x4f,32, 0xcc,
    });
    if (guarded) enable_native_instruction_guard(*cpu);
    const Words input{1,2,0xff800001,0x80000000,5,6,7,8};
    cpu->write(data, std::bit_cast<Ymm>(input));
    const auto id = cpu->create({.rip=code, .rdi=data, .rcx=UINT64_MAX, .r9=UINT64_MAX});
    const auto result = run(*cpu, id);
    check(result.reason == Reason::service && result.state.r9 == input[2] && result.state.rcx == input[3] &&
          read(*cpu,data+32) == std::bit_cast<Ymm>(input), "VEXTRACTPS raw bits, zero extension or source");
}

void subtract_unpack(bool guarded) {
    for (bool wide : {false, true}) {
        const uint8_t length = wide ? 4 : 0;
        auto cpu = program({
            0xc5,0xfe,0x6f,0x07, 0xc5,0xfe,0x6f,0x4f,32, 0xc5,0xfe,0x6f,0x57,64,
            0xc5,uint8_t(0xf9 | length),0xfb,0xd1, // vpsubq dst2, src0, src1
            0xc5,uint8_t(0xf8 | length),0x14,0xc9, // vunpcklps dst1, src0, src1
            0xc5,0xfe,0x7f,0x57,64, 0xc5,0xfe,0x7f,0x4f,32, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data, std::bit_cast<Ymm>(Words{0,1,0,0,4,5,6,7}));
        cpu->write(data+32, std::bit_cast<Ymm>(Words{1,0,1,0,8,9,10,11}));
        cpu->write(data+64, pattern(72));
        const auto id = cpu->create({.rip=code, .rdi=data});
        Words diff{UINT32_MAX,0,UINT32_MAX,UINT32_MAX,0xfffffffc,0xfffffffb,0xfffffffc,0xfffffffb};
        Words zip{0,1,1,0,4,8,5,9};
        if (!wide) {
            std::fill(diff.begin()+4, diff.end(), 0);
            std::fill(zip.begin()+4, zip.end(), 0);
        }
        check(run(*cpu, id).reason == Reason::service &&
              read(*cpu,data+64) == std::bit_cast<Ymm>(diff) &&
              read(*cpu,data+32) == std::bit_cast<Ymm>(zip), "VPSUBQ borrows and VUNPCKLPS lanes");
    }
}

void unpack_high_and_merge(bool guarded) {
    using Words = std::array<uint32_t, 8>;
    constexpr Words a{1,2,0x7f800001,4,5,6,7,8}, b{9,10,11,12,13,14,15,16};
    for (uint8_t opcode : {0x12, 0x16, 0x15}) for (bool wide : {false, true}) {
        if (wide && opcode != 0x15) continue;
        const uint8_t control = wide ? 0xf4 : 0xf0;
        const size_t width = opcode == 0x15 ? (wide ? 32 : 16) : 8;
        auto cpu = program({
            0xc5,0xfe,0x6f,0x0f,                // ymm1 = a
            0xc5,0xfe,0x6f,0x57,32,             // ymm2 = b
            0xc5,0xfe,0x6f,0x5f,64,             // poison ymm3
            0xc5,control,opcode,0xd2,           // dst2, src1, src2
            0xc5,0xfe,0x7f,0x57,96,
            0xc4,0xe1,control,opcode,0x1c,0x0f, // dst3, src1, [rdi+rcx]
            0xc5,0xfe,0x7f,0x9f,128,0,0,0, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        const auto operand = std::bit_cast<Ymm>(b);
        cpu->write(data, std::bit_cast<Ymm>(a));
        cpu->write(data+32, operand);
        cpu->write(data+64, pattern(77));
        cpu->write(data+page-width, {operand.data(), width});
        Words reg{}, mem{};
        if (opcode == 0x12) {
            reg = {11,12,a[2],4}; // VMOVHLPS
            mem = {9,10,a[2],4};  // VMOVLPS
        } else if (opcode == 0x16) {
            reg = mem = {1,2,9,10}; // VMOVLHPS / VMOVHPS
        } else {
            reg = mem = wide ? Words{a[2],11,4,12,7,15,8,16} : Words{a[2],11,4,12};
        }
        const auto id = cpu->create({.rip=code, .rdi=data, .rcx=page-width});
        check(run(*cpu,id).reason == Reason::service &&
              read(*cpu,data+96) == std::bit_cast<Ymm>(reg) &&
              read(*cpu,data+128) == std::bit_cast<Ymm>(mem), "high unpack and half merge source lanes and YMMH");
        const auto guard = pattern(99);
        cpu->write(data+128, guard);
        const auto partial = cpu->create({.rip=code, .rdi=data, .rcx=page-width+1});
        const auto fault = run(*cpu,partial);
        check(fault.reason == Reason::fault && fault.state.rip == code+23 &&
              fault.detail == "read_unmapped" && fault.fault_address == data+page-width+1 &&
              read(*cpu,data+128) == guard, "high unpack and half merge checked memory width");
    }
}

void unpack_qwords(bool guarded) {
    using Quads = std::array<uint64_t, 4>;
    constexpr Quads lhs{0x7ff0000000000123, 0xfff0000000000456, 0x8000000000000000, 0x8000000000000001};
    constexpr Quads rhs{0xfff8000012345678, 0x7ff80000abcdef01, 1, 0xfeedc0de98765432};
    // VUNPCKLPD, VUNPCKHPD, VPUNPCKLQDQ, VPUNPCKHQDQ. Each 128-bit lane
    // selects the low or high qword from both operands without FP conversion.
    for (uint8_t opcode : {0x14, 0x15, 0x6c, 0x6d}) for (bool wide : {false, true}) {
        const uint8_t control = wide ? 0xfd : 0xf9;
        const size_t width = wide ? 32 : 16;
        auto cpu = program({
            0xc5,0xfe,0x6f,0x07,              // ymm0 = lhs
            0xc5,0xfe,0x6f,0x57,32,           // ymm2 = rhs
            0xc5,control,opcode,0xc2,         // dst0, src0, src2
            0xc5,0xfe,0x7f,0x47,64,
            0xc5,0xfe,0x6f,0x07,
            0xc5,control,opcode,0xd2,         // dst2, src0, src2
            0xc5,0xfe,0x7f,0x57,96,
            0xc4,0xe1,control,opcode,0x04,0x0f, // dst0, src0, [rdi+rcx] (W=1)
            0xc5,0xfe,0x7f,0x87,128,0,0,0, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data, std::bit_cast<Ymm>(lhs));
        cpu->write(data+32, std::bit_cast<Ymm>(rhs));
        const auto operand = std::bit_cast<Ymm>(rhs);
        cpu->write(data+page-width, {operand.data(), width});
        const auto id = cpu->create({.rip=code, .rdi=data, .rcx=page-width});
        const auto i = opcode & 1;
        const auto expected = std::bit_cast<Ymm>(Quads{lhs[i], rhs[i], wide ? lhs[i+2] : 0, wide ? rhs[i+2] : 0});
        check(run(*cpu,id).reason == Reason::service &&
              read(*cpu,data+64) == expected && read(*cpu,data+96) == expected &&
              read(*cpu,data+128) == expected, "qword unpack raw bits, aliases, lane order and upper clear");
        const auto guard = pattern(99);
        cpu->write(data+128, guard);
        const auto partial = cpu->create({.rip=code, .rdi=data, .rcx=page-width+1});
        const auto fault = run(*cpu,partial);
        check(fault.reason == Reason::fault && fault.state.rip == code+31 &&
              fault.detail == "read_unmapped" && fault.fault_address == data+page-width+1 &&
              read(*cpu,data+128) == guard, "qword unpack short indexed operand");
    }
}

void reciprocal_estimates(bool guarded) {
    auto verify = [&](Words input, Words expected) {
        auto cpu = program({
            0x0f,0xae,0x57,64,            // ldmxcsr
            0xc5,0xfe,0x6f,0x27,
            0xc5,0xfc,0x53,0xec,          // vrcpps ymm5, ymm4
            0xc5,0xfe,0x7f,0x6f,32,
            0xc5,0xf8,0x53,0xe4,          // vrcpps xmm4, xmm4
            0xc5,0xfe,0x7f,0x27, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data, std::bit_cast<Ymm>(input));
        cpu->write(data+64, std::bit_cast<Ymm>(Words{0x5fa0}));
        const auto id = cpu->create({.rip=code, .rdi=data});
        check(run(*cpu,id).reason == Reason::service && cpu->jump_state(id).mxcsr == 0x5fa0 &&
              read(*cpu,data+32) == std::bit_cast<Ymm>(expected), "VRCPPS YMM estimate and MXCSR");
        std::fill(expected.begin()+4, expected.end(), 0);
        check(read(*cpu,data) == std::bit_cast<Ymm>(expected), "VRCPPS XMM alias and upper clear");
    };
    verify({0,0x80000000,1,0x807fffff,0x7f800000,0xff800000,0x7fc01234,0xff800123},
           {0x7f800000,0xff800000,0x7f800000,0xff800000,0,0x80000000,0x7fc01234,0xffc00123});
    verify({0x3f800000,0xc0000000,0x40400000,0x3fc00000,0x00800000,0x7e800000,0x7e800001,0xff7fffff},
           {0x3f800000,0xbf000000,0x3eaaaaab,0x3f2aaaab,0x7e800000,0x00800000,0,0x80000000});
}

void masked_float_memory(bool guarded) {
    constexpr uint64_t edge = data + page;
    constexpr uint32_t sign = 0x80000000u;
    const Words input{11,22,33,44,55,66,77,88};
    for (bool wide : {false,true}) for (bool disabled : {false,true}) {
        const uint8_t control = wide ? 0x75 : 0x71;
        auto cpu = program({
            0xc5,0xfe,0x6f,0x0f, 0xc5,0xfe,0x6f,0x57,32,
            0xc4,0xe2,control,0x2e,0x16,  // vmaskmovps [rsi], mask1, data2
            0xc4,0xe2,control,0x2c,0x0e,  // vmaskmovps dst1, mask1, [rsi]
            0xc5,0xfe,0x7f,0x4f,64, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        const unsigned count = wide ? 7 : 3;
        const auto base = edge - count * 4;
        Words mask{}, loaded{}, backing{};
        backing.fill(99);
        cpu->write(edge-32, std::bit_cast<Ymm>(backing));
        for (unsigned lane=0; lane<count; ++lane) {
            if (disabled || lane%2) mask[lane] = 0x7fffffff;
            else {
                mask[lane] = lane ? UINT32_MAX : sign;
                loaded[lane] = backing[8-count+lane] = input[lane];
            }
        }
        if (!wide) mask[4] = sign; // XMM must ignore the upper mask, too.
        cpu->write(data, std::bit_cast<Ymm>(mask));
        cpu->write(data+32, std::bit_cast<Ymm>(input));
        const auto id = cpu->create({.rip=code, .rdi=data, .rsi=disabled ? 0 : base});
        check(run(*cpu,id).reason == Reason::service && read(*cpu,data+64) == std::bit_cast<Ymm>(loaded) &&
              read(*cpu,edge-32) == std::bit_cast<Ymm>(backing), "VMASKMOVPS sign masks, alias and fault suppression");
    }
    for (bool store : {false,true}) {
        const uint8_t opcode = store ? 0x2e : 0x2c;
        auto cpu = program({0xc5,0xfe,0x6f,0x0f, 0xc4,0xe2,0x75,opcode,0x0e, 0xcc});
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data, std::bit_cast<Ymm>(Words{sign,0,sign}));
        cpu->write(edge-32, std::bit_cast<Ymm>(input));
        const auto id = cpu->create({.rip=code, .rdi=data, .rsi=edge-8});
        const auto fault = run(*cpu,id);
        check(fault.reason == Reason::fault && fault.state.rip == code+4 && fault.fault_address == edge &&
              fault.detail == (store ? "write_unmapped" : "read_unmapped") &&
              read(*cpu,edge-32) == std::bit_cast<Ymm>(input), "VMASKMOVPS enabled lane fault and atomic store");
    }
}

void scoped_equality(bool guarded) {
    for (bool signaling : {false,true}) {
        const Words a{0x80000000,1,0x7f800000,0x3f800000,0x7fc01234,0xff800000,0,0x40000000};
        const Words b{0,0,0x7f800000,0x40000000,0x7fc01234,0x7f800000,signaling ? 0xff800001u : 0xffc00001u,0x40000000};
        const Words equal{UINT32_MAX,UINT32_MAX,UINT32_MAX,0,0,0,0,UINT32_MAX};
        auto cpu = program({
            0xc5,0xfe,0x6f,0x27, 0xc5,0xfe,0x6f,0x5f,32, 0x0f,0xae,0x57,64,
            0xc5,0xdc,0xc2,0xfb,0x00, // vcmpeqps ymm7, ymm4, ymm3
            0xc5,0xdc,0xc2,0xdb,0x04, // vcmpneqps ymm3, ymm4, ymm3
            0xc5,0xfe,0x7f,0x3f, 0xc5,0xfe,0x7f,0x5f,32, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        enable_scoped_vdivss(*cpu);
        cpu->write(data, std::bit_cast<Ymm>(a));
        cpu->write(data+32, std::bit_cast<Ymm>(b));
        cpu->write(data+64, std::bit_cast<Ymm>(Words{0x9fc4}));
        const auto id = cpu->create({.rip=code, .rdi=data});
        check(run(*cpu,id).reason == Reason::service && cpu->jump_state(id).mxcsr == (signaling ? 0x9fc5u : 0x9fc4u) &&
              read(*cpu,data) == std::bit_cast<Ymm>(equal), "VCMPEQPS ordered quiet and sticky invalid");
        const auto unequal = std::bit_cast<Words>(read(*cpu,data+32));
        for (unsigned i=0; i<8; ++i) check(unequal[i] == ~equal[i], "VCMPNEQPS unordered quiet");
    }
}

void scoped_compare_mask(bool guarded) {
    constexpr uint32_t yes = UINT32_MAX, sign = 0x80000000u, one = 0x3f800000u, inf = 0x7f800000u;
    const Words a{sign, one, sign|one, inf, 0x7fc00001, 0, 1, sign|inf};
    const Words b{0, 0, one, inf, one, 0xff800001, 0, sign|one};
    const Words mask{yes, 0, yes, yes, 0, 0, yes, yes};
    auto cpu = program({
        0xc5,0xfe,0x6f,0x07, 0xc5,0xfe,0x6f,0x4f,32,
        0x0f,0xae,0x57,64,              // ldmxcsr
        0xc4,0x61,0x7c,0xc2,0xf9,0x02, // vcmpleps ymm15, ymm0, ymm1
        0xc5,0x7e,0x7f,0x7f,96,        // save mask
        0xc4,0xe3,0x7d,0x4a,0xc9,0xf0, // vblendvps ymm1, ymm0, ymm1, ymm15
        0xc5,0xfe,0x7f,0x4f,32,
        0xc5,0x84,0x55,0xc9,           // vandnps ymm1, ymm15, ymm1
        0xc4,0xc1,0x7d,0xfa,0xc7,      // vpsubd ymm0, ymm0, ymm15
        0xc4,0xc1,0x7d,0xfe,0xc7,      // vpaddd ymm0, ymm0, ymm15
        0xc5,0xfe,0x7f,0x07, 0xc5,0xfe,0x7f,0x4f,64, 0xcc,
    });
    if (guarded) enable_native_instruction_guard(*cpu);
    enable_scoped_vdivss(*cpu);
    cpu->write(data, std::bit_cast<Ymm>(a));
    cpu->write(data+32, std::bit_cast<Ymm>(b));
    cpu->write(data+64, std::bit_cast<Ymm>(Words{0x9fc4}));
    const auto id = cpu->create({.rip=code, .rdi=data});
    check(run(*cpu, id).reason == Reason::service && cpu->jump_state(id).mxcsr == 0x9fc5 &&
          read(*cpu,data+96) == std::bit_cast<Ymm>(mask), "VCMPLEPS signed zeros, NaNs, DAZ and sticky flags");
    const auto blended = std::bit_cast<Words>(read(*cpu,data+32));
    const auto masked = std::bit_cast<Words>(read(*cpu,data+64));
    for (unsigned i=0; i<8; ++i)
        check(blended[i] == (mask[i] ? b[i] : a[i]) && masked[i] == (a[i] & ~mask[i]),
              "VBLENDVPS high mask and VANDNPS destination alias");
    check(read(*cpu,data) == std::bit_cast<Ymm>(a), "VPSUBD and VPADDD mask roundtrip");

    Words out = a;
    uint32_t status = 0x1f80;
    check(detail::packed_float(0xc2,0,0,a,b,out,status) &&
          detail::packed_float(0xc2,0,4,a,b,out,status) &&
          detail::packed_float(0xc2,0,2,a,b,out,status) &&
          detail::packed_float(0xc2,0,3,a,b,out,status,false,true,true) &&
          out == a && status == 0x1f80, "CMPPS unsupported predicate isolation");
    check(!detail::packed_float(0xc2,0,0xe2,a,b,out,status,false,true,true) &&
          out[6] == 0 && status == 0x1f83, "VCMPLEPS gradual denormal and signaling predicate");
}

void scoped_divide(bool guarded) {
    constexpr uint32_t one = 0x3f800000, two = 0x40000000, inf = 0x7f800000;
    for (bool scoped : {false, true}) for (bool dst_lhs : {false, true}) {
        if (!scoped && dst_lhs) continue; // The default backend delegates this alias.
        // Use XMM1 for the destructive form so both rejected operands
        // can be inspected via the public scalar register pair.
        const uint8_t lhs_mem = dst_lhs ? 0x4f : 0x57;
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x07,         // vmovdqu ymm0, [rdi]
            0xc5, 0xfe, 0x6f, lhs_mem, 0x20, // vmovdqu ymm1/2, [rdi+32]
            0x0f, 0xae, 0x57, 0x40,         // ldmxcsr [rdi+64]
            0xc5, uint8_t(dst_lhs ? 0xf2 : 0xea), 0x5e, uint8_t(dst_lhs ? 0xc8 : 0xc0),
            0xc5, 0xfe, 0x7f, 0x07,
            0xc5, 0xfe, 0x7f, lhs_mem, 0x20,
            0x0f, 0xae, 0x5f, 0x40, 0xcc
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        if (scoped) enable_scoped_vdivss(*cpu);
        auto trial = [&](uint32_t a, uint32_t b, uint32_t expected, uint32_t flags,
                         uint32_t initial = 0x1f80, bool rejected = false) {
            const Words lhs{a, 11, 12, 13, 14, 15, 16, 17}, rhs{b, 21, 22, 23, 24, 25, 26, 27};
            cpu->write(data, std::bit_cast<Ymm>(rhs));
            cpu->write(data + 32, std::bit_cast<Ymm>(lhs));
            cpu->write(data + 64, std::bit_cast<Ymm>(Words{initial}));
            const auto id = cpu->create({.rip=code, .rdi=data});
            const auto step = run(*cpu, id, 4);
            if (rejected) {
                check(step.reason == Reason::fault && step.state.rip == code + 13 &&
                      step.detail == "unsupported_vdivss" &&
                      std::bit_cast<uint32_t>(cpu->scalar_args(id)[0]) == b &&
                      (!dst_lhs || std::bit_cast<uint32_t>(cpu->scalar_args(id)[1]) == a) &&
                      cpu->jump_state(id).mxcsr == initial, "VDIVSS unsupported control mutated state");
                return;
            }
            check(step.reason == Reason::budget && step.state.rip == code + 17 &&
                  run(*cpu, id).reason == Reason::service, "VDIVSS scoped step");
            const Words output{expected, 11, 12, 13};
            check(read(*cpu, data) == std::bit_cast<Ymm>(dst_lhs ? rhs : output) &&
                  read(*cpu, data + 32) == std::bit_cast<Ymm>(dst_lhs ? output : lhs),
                  "VDIVSS masked result, alias, source lanes or upper clearing");
            check(std::bit_cast<Words>(read(*cpu, data + 64))[0] == (initial | flags),
                  "VDIVSS sticky MXCSR and controls");
        };
        trial(one, two, 0x3f000000, 0, 0x1fa1);
        if (!scoped) {
            trial(one, 0, 0, 0, 0x1f80, true);
            trial(0, 0, 0, 0, 0x1f80, true);
            continue;
        }
        trial(one, 0, inf, 4, 0x1fa1);
        trial(one, 0x80000000, 0xff800000, 4);
        trial(0, 0, 0xffc00000, 1, 0x1fa4);
        trial(inf, inf, 0xffc00000, 1);
        trial(inf, 0, inf, 0);
        trial(0xbf800000, inf, 0x80000000, 0);
        trial(0x7fc12345, 0xff812345, 0x7fc12345, 1);
        trial(one, 0xff812345, 0xffc12345, 1);
        trial(one, 0x7fc54321, 0x7fc54321, 0);
        trial(one, 0x40400000, 0x3eaaaaab, 0x20);
        trial(0x7f7fffff, 0x3f000000, inf, 0x28);
        trial(0x00800000, two, 0x00400000, 0);
        trial(3, two, 2, 0x32); // Halfway between subnormal units 1 and 2.
        trial(1, two, 0, 0x32); // Denormal operand, underflow and inexact.
        trial(0x80800000, two, 0x80000000, 0x30, 0x9f80); // FTZ
        trial(one, 0x80000001, 0xff800000, 4, 0x1fc0); // DAZ
        trial(one, 0, 0, 0, 0x1d80, true); // Divide-by-zero unmasked.
        trial(one, two, 0, 0, 0x3f80, true); // Round down.
    }
}

void scoped_divide_operands(bool guarded) {
    constexpr uint32_t one = 0x3f800000, two = 0x40000000, snan = 0xff812345;
    constexpr auto edge = data + page - 4;
    // The divisor aliases the destination, while vvvv names a different high XMM.
    {
        auto cpu = program({
            0xc5,0x7e,0x6f,0x07,       // vmovdqu ymm8, [rdi]
            0xc5,0x7e,0x6f,0x4f,32,    // vmovdqu ymm9, [rdi+32]
            0x0f,0xae,0x57,64,
            0xc4,0x41,0x32,0x5e,0xc0, // vdivss xmm8, xmm9, xmm8
            0xc5,0x7e,0x7f,0x07,
            0xc5,0x7e,0x7f,0x4f,32,0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        enable_scoped_vdivss(*cpu);
        const Words lhs{one, snan, 12, 13, 14, 15, 16, 17};
        cpu->write(data, std::bit_cast<Ymm>(Words{two, 21, 22, 23, 24, 25, 26, 27}));
        cpu->write(data+32, std::bit_cast<Ymm>(lhs));
        cpu->write(data+64, std::bit_cast<Ymm>(Words{0x1f84}));
        const auto id = cpu->create({.rip=code, .rdi=data});
        const auto step = run(*cpu,id,4);
        check(step.reason == Reason::budget && step.state.rip == code+18 &&
              run(*cpu,id).reason == Reason::service && cpu->jump_state(id).mxcsr == 0x1f84 &&
              read(*cpu,data) == std::bit_cast<Ymm>(Words{0x3f000000, snan, 12, 13}) &&
              read(*cpu,data+32) == std::bit_cast<Ymm>(lhs), "VDIVSS VEX3 high register RHS alias");
    }
    for (bool indexed : {false, true}) {
        auto cpu = program({
            0xc5,0xfe,0x6f,0x07,
            0xc5,0xfe,0x6f,0x4f,32,
            0x0f,0xae,0x57,64,
            0xc4,0xe1,0x7a,0x5e,0x4c,0x96,0xf8, // vdivss xmm1, xmm0, [rsi+rdx*4-8]
            0xc5,0xfe,0x7f,0x4f,32,0xcc,
        });
        if (!indexed) cpu->write(code+13, std::array<uint8_t,10>{
            0xc5,0xfa,0x5e,0x0e, // vdivss xmm1, xmm0, [rsi]
            0xc5,0xfe,0x7f,0x4f,32,0xcc});
        if (guarded) enable_native_instruction_guard(*cpu);
        enable_scoped_vdivss(*cpu);
        auto trial = [&](uint32_t lhs, uint32_t rhs, uint32_t mode, uint32_t expected,
                         uint32_t flags, bool reject = false, bool cross = false) {
            const Words old{two, 21, 22, 23, 24, 25, 26, 27};
            cpu->write(data, std::bit_cast<Ymm>(Words{lhs, snan, 12, 13, 14, 15, 16, 17}));
            cpu->write(data+32, std::bit_cast<Ymm>(old));
            cpu->write(data+64, std::bit_cast<Ymm>(Words{mode}));
            cpu->write(edge, std::bit_cast<std::array<uint8_t,4>>(rhs));
            const auto at = edge + cross;
            const auto id = cpu->create({.rip=code, .rdi=data, .rsi=at-(indexed ? 4 : 0), .rdx=3});
            const auto step = run(*cpu,id);
            if (cross || reject) {
                check(step.reason == Reason::fault && step.state.rip == code+13 &&
                      (cross ? step.detail == "read_unmapped" && step.fault_address == at
                             : step.detail == "unsupported_vdivss") &&
                      cpu->jump_state(id).mxcsr == mode &&
                      std::bit_cast<uint32_t>(cpu->scalar_args(id)[0]) == lhs &&
                      std::bit_cast<uint32_t>(cpu->scalar_args(id)[1]) == old[0] &&
                      read(*cpu,data+32) == std::bit_cast<Ymm>(old), "VDIVSS m32 fault or control rejection");
                return;
            }
            check(step.reason == Reason::service && cpu->jump_state(id).mxcsr == (mode | flags) &&
                  read(*cpu,data+32) == std::bit_cast<Ymm>(Words{expected, snan, 12, 13}),
                  "VDIVSS m32 page edge, merged lanes and MXCSR");
        };
        trial(one, 0x40400000, 0x1f84, 0x3eaaaaab, 0x20);
        trial(one, snan, 0x1f80, 0xffc12345, 1);
        trial(one, 0x80000001, 0x1fc0, 0xff800000, 4);
        trial(0x80800000, two, 0x9f80, 0x80000000, 0x30);
        trial(one, 0, 0x1d80, 0, 0, true);
        trial(one, two, 0x3f80, 0, 0, true);
        trial(one, two, 0x1f80, 0, 0, false, true);
    }
}

void scalar_multiply_indexed(bool guarded) {
    auto cpu = program({
        0xc5, 0xfe, 0x6f, 0x07,       // vmovdqu (%rdi),%ymm0
        0xc5, 0xfe, 0x6f, 0x57, 0x20, // vmovdqu 32(%rdi),%ymm2
        0xc5, 0xfa, 0x59, 0x14, 0x87, // vmulss (%rdi,%rax,4),%xmm0,%xmm2
        0xc5, 0xfe, 0x7f, 0x07,
        0xc5, 0xfe, 0x7f, 0x57, 0x20,
        0xcc,
    });
    if (guarded) enable_native_instruction_guard(*cpu);
    const Words lhs{0x40400000, 11, 12, 13, 14, 15, 16, 17}; // 3
    const Words dst{0x40a00000, 21, 22, 23, 24, 25, 26, 27}; // 5
    const Words rhs{0x40800000, 0x40000000}; // choose 2 at byte offset 68
    cpu->write(data, std::bit_cast<Ymm>(lhs));
    cpu->write(data + 32, std::bit_cast<Ymm>(dst));
    cpu->write(data + 64, std::bit_cast<Ymm>(rhs));
    const auto thread = cpu->create({.rip = code, .rax = 17, .rdi = data});
    const auto step = run(*cpu, thread, 3);
    check(step.reason == Reason::budget && step.state.rip == code + 14, "indexed VMULSS budget");
    check(run(*cpu, thread).reason == Reason::service, "indexed VMULSS resume");
    const auto result = std::bit_cast<Words>(read(*cpu, data + 32));
    check(result[0] == 0x40c00000, "indexed VMULSS expected 3 * 2");
    check(result == Words{0x40c00000, 11, 12, 13}, "indexed VMULSS merge or upper clearing");
    check(read(*cpu, data) == std::bit_cast<Ymm>(lhs) &&
          read(*cpu, data + 64) == std::bit_cast<Ymm>(rhs), "indexed VMULSS changed operands");
}

void scalar_binary_page_edge(bool guarded) {
    constexpr uint64_t edge = data + page;
    for (uint8_t opcode : {0x59, 0x5c}) for (bool crosses : {false, true}) {
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x07,
            0xc5, 0xfe, 0x6f, 0x4f, 0x20,
            // VEX3.W1, first source xmm1, destination xmm0, last float via RIP.
            0xc4, 0xe1, 0xf2, opcode, 0x05, uint8_t(crosses ? 0xeb : 0xea), 0x1f, 0, 0,
            0xc5, 0xfe, 0x7f, 0x07, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data, std::bit_cast<Ymm>(Words{0x40000000}));
        cpu->write(data + 32, std::bit_cast<Ymm>(Words{0x40400000, 1, 2, 3, 4, 5, 6, 7}));
        cpu->write(edge - 4, std::bit_cast<std::array<uint8_t, 4>>(5.f));
        const auto id = cpu->create({.rip = code, .rdi = data});
        const auto step = run(*cpu, id);
        if (crosses) {
            check(step.reason == Reason::fault && step.state.rip == code + 9 &&
                  step.detail == "read_unmapped" && step.fault_address == edge - 3 &&
                  cpu->scalar_args(id) == std::array<float, 2>{2.f, 3.f}, "scalar m32 fault");
        } else {
            const auto expected = std::bit_cast<uint32_t>(opcode == 0x59 ? 15.f : -2.f);
            check(step.reason == Reason::service &&
                  read(*cpu, data) == std::bit_cast<Ymm>(Words{expected, 1, 2, 3}), "scalar m32 edge");
        }
    }
}

void scalar_subtract_alias(bool guarded) {
    auto cpu = program({
        0xc5, 0xfe, 0x6f, 0x27,       // vmovdqu (%rdi),%ymm4
        0xc5, 0xfe, 0x6f, 0x47, 0x20, // vmovdqu 32(%rdi),%ymm0
        0xc5, 0xda, 0x5c, 0xc0,       // vsubss %xmm0,%xmm4,%xmm0
        0xc5, 0xfe, 0x7f, 0x47, 0x40,
        0xc5, 0xda, 0x5c, 0x47, 0x20, // vsubss 32(%rdi),%xmm4,%xmm0
        0xc5, 0xfe, 0x7f, 0x47, 0x60, 0xcc,
    });
    if (guarded) enable_native_instruction_guard(*cpu);
    cpu->write(data, std::bit_cast<Ymm>(Words{0x40400000, 11, 12, 13, 14, 15, 16, 17}));
    cpu->write(data + 32, std::bit_cast<Ymm>(Words{0x40a00000, 21, 22, 23, 24, 25, 26, 27}));
    const auto thread = cpu->create({.rip = code, .rdi = data});
    check(run(*cpu, thread).reason == Reason::service, "VSUBSS execution");
    const auto expected = std::bit_cast<Ymm>(Words{0xc0000000, 11, 12, 13}); // 3 - 5
    check(read(*cpu, data + 64) == expected, "VSUBSS RHS alias");
    check(read(*cpu, data + 96) == expected, "VSUBSS memory");
}

void scalar_multiply_rhs_alias(bool guarded) {
    auto trial = [guarded](uint32_t a, uint32_t b, uint32_t expected, uint32_t flags) {
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x0f,       // vmovdqu (%rdi),%ymm1
            0xc5, 0xfe, 0x6f, 0x57, 0x20, // vmovdqu 32(%rdi),%ymm2
            0xc5, 0xf2, 0x59, 0xd2,       // vmulss %xmm2,%xmm1,%xmm2
            0xc5, 0xfe, 0x7f, 0x0f,
            0xc5, 0xfe, 0x7f, 0x57, 0x20,
            0x0f, 0xae, 0x5f, 0x40, 0xcc, // stmxcsr 64(%rdi)
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        const Words lhs{a, 11, 12, 13, 14, 15, 16, 17};
        const Words rhs{b, 21, 22, 23, 24, 25, 26, 27};
        cpu->write(data, std::bit_cast<Ymm>(lhs));
        cpu->write(data + 32, std::bit_cast<Ymm>(rhs));
        const auto thread = cpu->create({.rip = code, .rdi = data});
        const auto step = run(*cpu, thread, 3);
        check(step.reason == Reason::budget && step.state.rip == code + 13, "VMULSS alias budget");
        check(run(*cpu, thread).reason == Reason::service, "VMULSS alias resume");
        const auto result = std::bit_cast<Words>(read(*cpu, data + 32));
        check(result[0] == expected, "VMULSS dst == rhs result");
        check(result == Words{expected, 11, 12, 13}, "VMULSS source lanes or YMM upper clearing");
        check(read(*cpu, data) == std::bit_cast<Ymm>(lhs), "VMULSS changed lhs");
        check(std::bit_cast<Words>(read(*cpu, data + 64))[0] == (0x1f80 | flags), "VMULSS MXCSR");
    };
    trial(0x7f800000, 0xc0000000, 0xff800000, 0); // infinity * -2
    trial(0, 0xff800000, 0xffc00000, 1); // invalid operation
    trial(0xffc12345, 0x7f800001, 0xffc12345, 1); // qNaN precedence, sNaN invalid
    trial(0x3f800000, 0x7f812345, 0x7fc12345, 1); // quiet signaling payload
    trial(0x40400000, 0x40000000, 0x40c00000, 0); // 3 * 2 = 6
    trial(0, 0xc0000000, 0x80000000, 0); // +0 * -2 = -0
    trial(0x3f800001, 0x3f800001, 0x3f800002, 0x20); // rounded product
    trial(0x00800001, 0x3f000000, 0x00400000, 0x30); // tiny and inexact
}

template<class Float>
void packed_fma_registers(bool guarded) {
    using Lanes = std::array<Float, 32 / sizeof(Float)>;
    constexpr bool pd = sizeof(Float) == 8;
    constexpr Float eps = pd ? 0x1p-52 : 0x1p-23;
    for (bool wide : {false, true}) {
        const uint8_t vex = (pd ? 0xf1 : 0x71) | (wide ? 4 : 0);
        auto trial = [&](uint8_t opcode, Lanes dst, Lanes src1, Lanes src2, Lanes expected,
                         uint32_t flags, uint8_t modrm = 0xc2) {
            auto cpu = program({
                0xc5, 0xfe, 0x6f, 0x07, 0xc5, 0xfe, 0x6f, 0x4f, 32, 0xc5, 0xfe, 0x6f, 0x57, 64,
                0x0f, 0xae, 0x57, 96, // ldmxcsr
                0xc4, 0xe2, vex, opcode, modrm,
                0xc5, 0xfe, 0x7f, 0x07, 0xc5, 0xfe, 0x7f, 0x4f, 32, 0xc5, 0xfe, 0x7f, 0x57, 64,
                0x0f, 0xae, 0x5f, 96, 0xcc});
            if (guarded) enable_native_instruction_guard(*cpu);
            cpu->write(data, std::bit_cast<Ymm>(dst));
            cpu->write(data + 32, std::bit_cast<Ymm>(src1));
            cpu->write(data + 64, std::bit_cast<Ymm>(src2));
            cpu->write(data + 96, std::bit_cast<Ymm>(Words{0x1f84}));
            const auto id = cpu->create({.rip = code, .rdi = data});
            check(run(*cpu, id).reason == Reason::service, "packed FMA register decode");
            if (!wide) std::fill(expected.begin() + expected.size() / 2, expected.end(), 0);
            check(read(*cpu, data) == std::bit_cast<Ymm>(expected), "packed FMA lanes or VEX clearing");
            check(read(*cpu, data + 32) == std::bit_cast<Ymm>(src1) &&
                  read(*cpu, data + 64) == std::bit_cast<Ymm>(src2), "packed FMA changed sources");
            check(std::bit_cast<Words>(read(*cpu, data + 96))[0] == (0x1f84 | flags), "packed FMA MXCSR");
        };
        for (unsigned signs : {0u, 2u, 4u, 6u}) {
            const Float product = signs & 4 ? -1 : 1, addend = signs & 2 ? -1 : 1;
            // Lane 0 must retain the exact fused residual. Only the final
            // YMM lane rounds an inexact half-ULP tie, regardless of signs.
            Lanes a{1 + eps, 2}, b{1 - eps, 3}, c{-product * addend, 5};
            Lanes out{-product * eps * eps, 6 * product + 5 * addend};
            for (size_t i = 2; i + 1 < a.size(); ++i) {
                a[i] = Float(i);
                b[i] = -2;
                c[i] = 7;
                out[i] = -2 * product * a[i] + 7 * addend;
            }
            a.back() = b.back() = 1;
            c.back() = product * addend * eps / 2;
            out.back() = product;
            const auto flags = wide ? 0x20u : 0u;
            trial(0x98 + signs, a, c, b, out, flags); // 132
            trial(0xa8 + signs, b, a, c, out, flags); // 213
            trial(0xb8 + signs, c, a, b, out, flags); // 231
        }
        trial(0x98, {2, 3}, {3, 5}, {7, 11}, {7, 14}, 0, 0xc0); // dst * dst + src1
    }
}

void vex3_scalar_registers(bool guarded) {
    auto cpu = program({
        0xc5, 0xfe, 0x6f, 0x27,                // ymm4
        0xc5, 0xfe, 0x6f, 0x7f, 32,            // ymm7
        0xc5, 0xfe, 0x6f, 0x4f, 64,            // ymm1
        0xc5, 0x7e, 0x6f, 0x4f, 64,            // ymm9
        0xc4, 0xe2, 0x41, 0xbf, 0xe1,          // vfnmsub231ss xmm4, xmm7, xmm1
        0xc4, 0xc1, 0x42, 0x58, 0xc9,          // vaddss xmm1, xmm7, xmm9
        0xc4, 0x41, 0x42, 0x59, 0xc9,          // vmulss xmm9, xmm7, xmm9
        0xc5, 0xfe, 0x7f, 0x27,
        0xc5, 0xfe, 0x7f, 0x4f, 32,
        0xc5, 0x7e, 0x7f, 0x4f, 64, 0xcc});
    if (guarded) enable_native_instruction_guard(*cpu);
    using Lanes = std::array<float, 8>;
    cpu->write(data, std::bit_cast<Ymm>(Lanes{2,1,2,3,4,5,6,7}));
    cpu->write(data + 32, std::bit_cast<Ymm>(Lanes{3,11,12,13,14,15,16,17}));
    cpu->write(data + 64, std::bit_cast<Ymm>(Lanes{5,21,22,23,24,25,26,27}));
    const auto id = cpu->create({.rip=code, .rdi=data});
    check(run(*cpu, id).reason == Reason::service, "VEX3 scalar register decode");
    check(read(*cpu, data) == std::bit_cast<Ymm>(Lanes{-17,1,2,3}), "VFNMSUB231SS");
    check(read(*cpu, data + 32) == std::bit_cast<Ymm>(Lanes{8,11,12,13}), "VEX3 VADDSS");
    check(read(*cpu, data + 64) == std::bit_cast<Ymm>(Lanes{15,11,12,13}), "VEX3 VMULSS");
}

void scalar_fma(bool guarded) {
    auto trial = [guarded](uint32_t dst, uint32_t lhs, uint32_t rhs, uint32_t expected, uint32_t flags, uint32_t initial_flags = 0,
                    uint8_t opcode = 0xa9, uint8_t operands = 0xc2) {
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x07,       // vmovdqu (%rdi),%ymm0
            0xc5, 0xfe, 0x6f, 0x4f, 0x20, // vmovdqu 32(%rdi),%ymm1
            0xc5, 0xfe, 0x6f, 0x57, 0x40, // vmovdqu 64(%rdi),%ymm2
            0x0f, 0xae, 0x57, 0x60,       // ldmxcsr 96(%rdi)
            0xc4, 0xe2, 0x71, opcode, operands, // scalar FMA213 with lhs in xmm1
            0xc5, 0xfe, 0x7f, 0x07,
            0xc5, 0xfe, 0x7f, 0x4f, 0x20,
            0xc5, 0xfe, 0x7f, 0x57, 0x40,
            0x0f, 0xae, 0x5f, 0x60, 0xcc, // stmxcsr 96(%rdi) then service
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        const Words a{lhs, 11, 12, 13, 14, 15, 16, 17}, b{rhs, 21, 22, 23, 24, 25, 26, 27};
        cpu->write(data, std::bit_cast<Ymm>(Words{dst, 1, 2, 3, 4, 5, 6, 7}));
        cpu->write(data + 32, std::bit_cast<Ymm>(a));
        cpu->write(data + 64, std::bit_cast<Ymm>(b));
        cpu->write(data + 96, std::bit_cast<Ymm>(Words{0x1f80 | initial_flags}));
        const auto thread = cpu->create({.rip = code, .rdi = data});
        std::fenv_t saved;
        check(!std::fegetenv(&saved) && !std::fesetround(FE_UPWARD) &&
              !std::feraiseexcept(FE_DIVBYZERO), "host FP setup");
        const auto before = run(*cpu, thread, 4);
        check(before.reason == Reason::budget && before.state.rip == code + 18, "scalar FMA213SS stop before instruction");
        const auto step = run(*cpu, thread, 1);
        const bool preserved = std::fegetround() == FE_UPWARD && std::fetestexcept(FE_DIVBYZERO);
        check(!std::fesetenv(&saved) && preserved, "scalar FMA213SS host environment");
        check(step.reason == Reason::budget && step.state.rip == code + 23, "scalar FMA213SS budget");
        check(run(*cpu, thread).reason == Reason::service, "scalar FMA213SS resume");
        check(read(*cpu, data) == std::bit_cast<Ymm>(Words{expected, 1, 2, 3}), "scalar FMA213SS lanes");
        check(read(*cpu, data + 32) == std::bit_cast<Ymm>(a) &&
              read(*cpu, data + 64) == std::bit_cast<Ymm>(b), "scalar FMA213SS sources");
        check(std::bit_cast<Words>(read(*cpu, data + 96))[0] == (0x1f80 | flags | initial_flags), "scalar FMA213SS MXCSR");
    };
    trial(0x40000000, 0x40400000, 0x40a00000, 0x41300000, 0, 1); // 2 * 3 + 5 = 11
    // (1 + 2^-23) * (1 - 2^-23) - 1 = -2^-46. Separate MUL + ADD would yield zero.
    trial(0x3f800001, 0x3f7ffffe, 0xbf800000, 0xa8800000, 0);
    trial(0x3f800000, 0x3f800000, 0x33800000, 0x3f800000, 0x20); // tie rounds to even
    // Both products round to minimum normal. Only the second is still
    // tiny after binary32 precision rounding with an unbounded exponent.
    trial(0x00800001, 0x3f7ffffe, 0, 0x00800000, 0x20);
    trial(0x00800000, 0x3f7fffff, 0, 0x00800000, 0x30);
    trial(0x00800001, 0x3f000000, 0, 0x00400000, 0x30); // tiny and inexact
    trial(0x00800000, 0x3f000000, 0, 0x00400000, 0);    // exact subnormal
    trial(0x7f7fffff, 0x40000000, 0, 0x7f800000, 0x28); // overflow and inexact
    trial(0x7fc00011, 0xffc00022, 0x7fc00033, 0xffc00022, 0); // priority and payload
    trial(0x7f800044, 0xffc00022, 0x7fc00033, 0xffc00022, 1); // signaling operand
    trial(0x7fc00011, 0xff800055, 0x7fc00033, 0xffc00055, 1); // quiet signaling result
    trial(0x7f800000, 0, 0x7fc00033, 0x7fc00033, 0); // addend NaN suppresses invalid product
    trial(0x7f800000, 0, 0x3f800000, 0xffc00000, 1); // infinity times zero
    trial(0x7f800000, 1, 0xff800000, 0xffc00000, 1); // opposite infinities
    trial(0x7f800000, 1, 0x3f800000, 0x7f800000, 2); // denormal multiplicand
    trial(0x3f800000, 0xbf800000, 0xff800000, 0xff800000, 0); // infinite addend
    // Alternate signs are part of the fused operation, including for
    // zero, infinity and NaN processing. The fixtures use native x86 results.
    trial(0x40000000, 0x40400000, 0x40a00000, 0x3f800000, 0, 4, 0xab);
    trial(0x40000000, 0x40400000, 0x40a00000, 0xbf800000, 0, 4, 0xad);
    trial(0x40000000, 0x40400000, 0x40a00000, 0xc1300000, 0, 4, 0xaf);
    trial(0x3f800001, 0x3f7ffffe, 0x3f800000, 0x28800000, 0, 4, 0xad);
    trial(0, 0x40000000, 0x80000000, 0x80000000, 0, 4, 0xad);
    trial(0x00800001, 0x3f000000, 0, 0x80400000, 0x30, 4, 0xad);
    trial(0x7fc00011, 0xff800055, 0x7fc00033, 0xffc00055, 1, 4, 0xad);
    trial(0x7f800000, 1, 0x7f800000, 0xffc00000, 1, 4, 0xad);
    trial(0x7f800000, 1, 0x7f800000, 0xff800000, 2, 4, 0xaf);
    trial(0x3f800000, 0xbf800000, 0xff800000, 0x7f800000, 0, 4, 0xab);
    trial(0x40000000, 0x40400000, 0, 0xc0800000, 0, 4, 0xad, 0xc0);
}

void scalar_fma_double(bool guarded) {
    using Lanes = std::array<uint64_t, 4>;
    auto trial = [guarded](double dst, double lhs, double rhs, double expected, uint32_t flags, uint8_t opcode = 0xa9) {
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x07,
            0xc5, 0xfe, 0x6f, 0x4f, 0x20,
            0xc5, 0xfe, 0x6f, 0x57, 0x40,
            0x0f, 0xae, 0x57, 0x60,
            0xc4, 0xe2, 0xf9, opcode, 0xca, // scalar FMA with destination xmm1
            0xc5, 0xfe, 0x7f, 0x07,
            0xc5, 0xfe, 0x7f, 0x4f, 0x20,
            0xc5, 0xfe, 0x7f, 0x57, 0x40,
            0x0f, 0xae, 0x5f, 0x60, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        const Lanes a{std::bit_cast<uint64_t>(lhs), 11, 12, 13}, b{std::bit_cast<uint64_t>(rhs), 21, 22, 23};
        cpu->write(data, std::bit_cast<Ymm>(a));
        cpu->write(data + 32, std::bit_cast<Ymm>(Lanes{std::bit_cast<uint64_t>(dst), 1, 2, 3}));
        cpu->write(data + 64, std::bit_cast<Ymm>(b));
        cpu->write(data + 96, std::bit_cast<Ymm>(Words{0x1f81}));
        auto thread = cpu->create({.rip = code, .rdi = data});
        const auto step = run(*cpu, thread, 5);
        check(step.reason == Reason::budget && step.state.rip == code + 23, "VFMADD213SD budget");
        check(run(*cpu, thread).reason == Reason::service, "VFMADD213SD resume");
        check(read(*cpu, data + 32) == std::bit_cast<Ymm>(Lanes{std::bit_cast<uint64_t>(expected), 1}),
              "VFMADD213SD result and upper lanes");
        check(read(*cpu, data) == std::bit_cast<Ymm>(a) &&
              read(*cpu, data + 64) == std::bit_cast<Ymm>(b), "VFMADD213SD sources");
        check(std::bit_cast<Words>(read(*cpu, data + 96))[0] == (0x1f81 | flags), "VFMADD213SD MXCSR");
    };
    trial(2, 3, 5, 11, 0);
    for (uint8_t signs : {0, 2, 4, 6}) {
        const int mul = signs & 4 ? -1 : 1, add = signs & 2 ? -1 : 1;
        trial(2, 3, 5, 10 * mul + 3 * add, 0, 0x99 + signs);
        trial(2, 3, 5, 15 * mul + 2 * add, 0, 0xb9 + signs);
    }
    trial(1 + 0x1p-52, 1 - 0x1p-52, -1, -0x1p-104, 0); // cancellation requires fusion
    trial(1, 1, 0x1p-53, 1, 0x20);
    trial(0x1p-1022, 1 - 0x1p-53, 0, 0x1p-1022, 0x30);
    trial(0x1p-1074, 1, 0, 0x1p-1074, 2);
}

void scalar_fma_memory(bool guarded) {
    constexpr uint64_t edge = data + page;
    const Words dst{0x40000000, 1, 2, 3, 4, 5, 6, 7}, lhs{0x40400000, 11, 12, 13, 14, 15, 16, 17};
    auto single = [&](uint8_t opcode, float expected, bool crosses = false) {
        // At the end of the instruction RIP is code+22. Read exactly the
        // last float in the page, or start one byte too late.
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x07,
            0xc5, 0xfe, 0x6f, 0x4f, 0x20,
            0x0f, 0xae, 0x57, 0x40,
            0xc4, 0xe2, 0x71, opcode, 0x05, uint8_t(crosses ? 0xe7 : 0xe6), 0x1f, 0, 0,
            0xc5, 0xfe, 0x7f, 0x07,
            0xc5, 0xfe, 0x7f, 0x4f, 0x20,
            0x0f, 0xae, 0x5f, 0x40, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data, std::bit_cast<Ymm>(dst));
        cpu->write(data + 32, std::bit_cast<Ymm>(lhs));
        cpu->write(data + 64, std::bit_cast<Ymm>(Words{0x1f84}));
        cpu->write(edge - 4, std::bit_cast<std::array<uint8_t, 4>>(5.f));
        const auto id = cpu->create({.rip = code, .rdi = data});
        const auto step = run(*cpu, id, 4);
        if (crosses) {
            check(step.reason == Reason::fault && step.state.rip == code + 13 &&
                  step.detail == "read_unmapped" && step.fault_address == edge - 3 &&
                  cpu->scalar_args(id) == std::array<float, 2>{2.f, 3.f}, "VFNMSUB213SS read fault");
            return;
        }
        check(step.reason == Reason::budget && step.state.rip == code + 22, "FMA213SS RIP-relative length");
        const auto resumed = run(*cpu, id);
        check(resumed.reason == Reason::service && resumed.trap_pc == code + 35, "FMA213SS memory resume");
        check(read(*cpu, data) == std::bit_cast<Ymm>(Words{std::bit_cast<uint32_t>(expected), 1, 2, 3}) &&
              read(*cpu, data + 32) == std::bit_cast<Ymm>(lhs) &&
              std::bit_cast<Words>(read(*cpu, data + 64))[0] == 0x1f84, "FMA213SS memory sign and lanes");
    };
    single(0xa9, 11);
    single(0xab, 1);
    single(0xad, -1);
    single(0xaf, -11);
    single(0xaf, -11, true);
    for (uint8_t signs : {0, 2, 4, 6}) {
        const int mul = signs & 4 ? -1 : 1, add = signs & 2 ? -1 : 1;
        single(0x99 + signs, 10 * mul + 3 * add);
        single(0xb9 + signs, 15 * mul + 2 * add);
    }
    single(0xbf, -17, true);

    // (1 + 2^-52)^2 - (1 + 2^-51) leaves 2^-104 only with a fused operation.
    using Lanes = std::array<uint64_t, 4>;
    constexpr double a = 1 + 0x1p-52;
    for (bool crosses : {false, true}) {
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x07,
            0xc4, 0xe2, 0xf9, 0xa9, 0x44, 0xce, 0xe8, // vfmadd213sd -24(%rsi,%rcx,8),%xmm0,%xmm0
            0xc5, 0xfe, 0x7f, 0x07, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data, std::bit_cast<Ymm>(Lanes{std::bit_cast<uint64_t>(a), 11, 12, 13}));
        cpu->write(edge - 8, std::bit_cast<std::array<uint8_t, 8>>(-1 - 0x1p-51));
        const auto id = cpu->create({.rip = code, .rdi = data, .rsi = edge - 24 + crosses, .rcx = 5});
        const auto result = run(*cpu, id);
        if (crosses) {
            check(result.reason == Reason::fault && result.state.rip == code + 4 &&
                  result.detail == "read_unmapped" && result.fault_address == edge - 7 &&
                  cpu->double_arg(id) == a, "VFMADD213SD indexed read fault");
        } else {
            check(result.reason == Reason::service && result.trap_pc == code + 15 &&
                  read(*cpu, data) == std::bit_cast<Ymm>(Lanes{std::bit_cast<uint64_t>(0x1p-104), 11}),
                  "VFMADD213SD indexed memory, alias and lanes");
        }
    }
}

void vector_and_alias(bool guarded) {
    for (uint8_t vex : {0xf8, 0xf9}) {
        auto cpu = program({
            0xc5,0xfe,0x6f,0x07,        // ymm0 = signed bits
            0xc5,0xfe,0x6f,0x57,0x20,   // ymm2 = sign masks
            0xc5,vex,0x54,0xd2,         // xmm2 = xmm0 & xmm2
            0xc5,0xfe,0x7f,0x57,0x40,0xcc});
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data, std::bit_cast<Ymm>(Words{0xbf800000,0,0x80000000,0x3f800000}));
        Words masks{};
        masks.fill(0x7fffffff);
        cpu->write(data + 32, std::bit_cast<Ymm>(masks));
        auto id = cpu->create({.rip=code, .rdi=data});
        check(run(*cpu,id).reason == Reason::service &&
              read(*cpu,data+64) == std::bit_cast<Ymm>(Words{0x3f800000,0,0,0x3f800000}),
              "VANDPS/PD destination aliases mask");
    }
}

void integer_lanes() {
    arithmetic({0xc5,0xf8,0x54,0xd1}, {0,1,32,1}, "VANDPS independent destination");
    arithmetic({0xc5,0xf9,0x54,0x15,0x0a,0x10,0,0}, {0,1,32,1}, "VANDPD relative");
    // RIP-relative operands point at data+32. Every destination starts dirty.
    const Words sum{UINT32_MAX, 0x80000020, 64, 44};
    arithmetic({0xc5, 0xf9, 0xfe, 0xd1}, sum, "VPADDD register");
    arithmetic({0xc5, 0xf9, 0xfe, 0x15, 0x0a, 0x10, 0, 0}, sum, "VPADDD relative");
    arithmetic({0xc4, 0xe2, 0x79, 0x3f, 0x15, 0x09, 0x10, 0, 0},
               {UINT32_MAX, 0x80000001, 32, 33}, "VPMAXUD unsigned");
    arithmetic({0xc5, 0xf9, 0x76, 0xd1}, {0, 0, UINT32_MAX, 0}, "VPCMPEQD XMM");
    arithmetic({0xc4, 0xe2, 0x79, 0x45, 0x15, 0x09, 0x10, 0, 0},
               {UINT32_MAX, 1, 0, 0}, "VPSRLVD unsigned shift bounds");
    arithmetic({0xc4, 0xe2, 0x79, 0x47, 0x15, 0x09, 0x10, 0, 0},
               {UINT32_MAX, 0x80000000, 0, 0}, "VPSLLVD shift bounds");
    arithmetic({0xc5, 0xf9, 0xdf, 0xd1}, {0, 30, 0, 32}, "VPANDN operand order");
    arithmetic({0xc5, 0xf1, 0xfe, 0xd1}, {0, 62, 64, 66}, "VPADDD vvvv");
    arithmetic({0xc5, 0xf9, 0xfe, 0xd0}, {0xfffffffe, 2, 64, 22}, "VPADDD wrap");
    arithmetic({0xc5, 0xf9, 0xdb, 0xd1}, {0, 1, 32, 1}, "VPAND register");
    arithmetic({0xc5, 0xf9, 0xdb, 0x15, 0x0a, 0x10, 0, 0}, {0, 1, 32, 1}, "VPAND relative");
    arithmetic({0xc5, 0xf9, 0xfa, 0xd1}, {UINT32_MAX, 0x7fffffe2, 0, 0xffffffea}, "VPSUBD wrap");
    arithmetic({0xc5, 0xf9, 0x70, 0xd0, 0x1b}, {11, 32, 0x80000001, UINT32_MAX}, "VPSHUFD reverse");
    arithmetic({0xc5, 0xf9, 0x70, 0xd1, 0xb1}, {31, 0, 33, 32}, "VPSHUFD pair swap");
}

void packed_float_boundaries() {
    using Words = std::array<uint32_t, 8>;
    Words input{16777217u, 16777219u, 0x80000000u}, result{};
    uint32_t status = 0x1f80;
    check(!detail::packed_float(0x5b, 0, 0, {}, input, result, status) &&
          result[0] == 0x4b800000u && result[1] == 0x4b800002u &&
          result[2] == 0xcf000000u && status == 0x1fa0, "nearest even integer conversion");
    status = 0x1f80;
    input = {0xcf000000u, 0x80000000u};
    check(!detail::packed_float(0x5b, 2, 0, {}, input, result, status) &&
          result[0] == 0x80000000u && !result[1] && status == 0x1f80, "exact INT32_MIN");
    input = {0x4f000000u, 0x7fc00123u, 0xbfc00000u};
    check(!detail::packed_float(0x5b, 2, 0, {}, input, result, status) &&
          result[0] == 0x80000000u && result[1] == 0x80000000u &&
          result[2] == UINT32_MAX && status == 0x1fa1, "indefinite and truncated lanes");
    status = 0x1f80;
    input = {0x80000000u, 0x7fc00123u};
    check(!detail::packed_float(0x5f, 0, 0, {}, input, result, status) &&
          result == input && status == 0x1f81, "MAXPS second operand");
    status = 0x9f80;
    check(detail::packed_float(0x58, 0, 0, {}, {}, result, status) &&
          result == input && status == 0x9f80, "unsupported controls changed state");
}

void packed_double_lanes(bool guarded) {
    using Doubles = std::array<double, 4>;
    auto trial = [&](std::initializer_list<uint8_t> op, Ymm dst, Ymm src, Ymm expected,
                     uint32_t flags, const char* name) {
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x07,     // ymm0 = dst
            0xc5, 0xfe, 0x6f, 0x4f, 32, // ymm1 = src
            0x0f, 0xae, 0x57, 64});
        cpu->write(code + 13, {op.begin(), op.size()});
        constexpr uint8_t stores[]{
            0xc5, 0xfe, 0x7f, 0x07, 0xc5, 0xfe, 0x7f, 0x4f, 32, 0x0f, 0xae, 0x5f, 64, 0xcc};
        cpu->write(code + 13 + op.size(), stores);
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data, dst);
        cpu->write(data + 32, src);
        cpu->write(data + 64, std::bit_cast<Ymm>(Words{0x1f84}));
        const auto id = cpu->create({.rip = code, .rdi = data});
        const auto step = run(*cpu, id, 4);
        check(step.reason == Reason::budget && step.state.rip == code + 13 + op.size() &&
              run(*cpu, id).reason == Reason::service && read(*cpu, data) == expected &&
              read(*cpu, data + 32) == src &&
              std::bit_cast<Words>(read(*cpu, data + 64))[0] == (0x1f84 | flags), name);
    };
    auto pd = [](Doubles lanes) { return std::bit_cast<Ymm>(lanes); };
    const auto ints = std::bit_cast<Ymm>(Words{0x80000000, 0x7fffffff, 0xffffffff, 0x1000001});
    trial({0xc5, 0xfa, 0xe6, 0xc1}, pattern(17), ints, pd({INT32_MIN, INT32_MAX}), 0,
          "VCVTDQ2PD xmm from low qword");
    trial({0xc5, 0xfe, 0xe6, 0xc0}, ints, pattern(17), pd({INT32_MIN, INT32_MAX, -1, 16777217}), 0,
          "VCVTDQ2PD ymm from aliased xmm");
    trial({0xc5, 0xfd, 0x5a, 0xc0}, pd({1 + 0x1p-24, 1 + 3 * 0x1p-24, -0.0, 0x1p-149}), pattern(9),
          std::bit_cast<Ymm>(Words{0x3f800000, 0x3f800002, 0x80000000, 1}), 0x20,
          "VCVTPD2PS ties to even, signed zero and exact subnormal");
    trial({0xc5, 0xfd, 0x5a, 0xc1}, pattern(9), pd({0x1p128, -0x1p128, 0x1p-150, -0x1p-150}),
          std::bit_cast<Ymm>(Words{0x7f800000, 0xff800000, 0, 0x80000000}), 0x38,
          "VCVTPD2PS overflow, underflow and inexact");
    for (bool wide : {false, true}) {
        const uint8_t vex = wide ? 0xfd : 0xf9;
        // RIP after the instruction is code + 21. The operand is data + 32.
        trial({0xc5, vex, 0x58, 0x05, 0x0b, 0x10, 0, 0}, pd({3, -2, 1, 6}), pd({4, 5, 0x1p-53, -7}),
              pd({7, 3, wide ? 1. : 0., wide ? -1. : 0.}), wide ? 0x20 : 0, "VADDPD RIP tie");
        constexpr double indefinite = std::bit_cast<double>(0xfff8000000000000ull);
        trial({0xc5, vex, 0x59, 0xc1}, pd({3, -2, 0, 6}), pd({4, 5, std::numeric_limits<double>::infinity(), -7}),
              pd({12, -10, wide ? indefinite : 0., wide ? -42. : 0.}),
              wide ? 1 : 0, "VMULPD active invalid lane");
        trial({0xc5, uint8_t(vex - 8), 0x5c, 0xc0}, pd({3, -2, 1, 6}), pd({4, 5, 8, -7}),
              pd({1, 7, wide ? 7. : 0., wide ? -13. : 0.}), 0, "VSUBPD right alias");
        const size_t width = wide ? 16 : 8;
        for (bool crosses : {false, true}) {
            auto cpu = program({
                0xc5, 0xfe, 0x6f, 0x07,
                0xc5, uint8_t(wide ? 0xfe : 0xfa), 0xe6, 0x44, 0x86, 0xf8, // -8(%rsi,%rax,4)
                0xc5, 0xfe, 0x7f, 0x07, 0xcc});
            if (guarded) enable_native_instruction_guard(*cpu);
            const auto at = data + page - width;
            cpu->write(data, pd({7, 8, 9, 10}));
            cpu->write(at, std::span(ints).first(width));
            const auto id = cpu->create({.rip = code, .rax = 5, .rdi = data, .rsi = at - 12 + crosses});
            const auto result = run(*cpu, id);
            if (crosses)
                check(result.reason == Reason::fault && result.state.rip == code + 4 &&
                      result.detail == "read_unmapped" && result.fault_address == at + 1 &&
                      cpu->double_arg(id, 0) == 7, "VCVTDQ2PD SIB read fault");
            else
                check(result.reason == Reason::service && read(*cpu, data) ==
                      pd({INT32_MIN, INT32_MAX, wide ? -1. : 0., wide ? 16777217. : 0.}),
                      "VCVTDQ2PD SIB exact memory width");
        }
    }
}

void packed_float_xmm(bool guarded) {
    constexpr uint64_t edge = data + page;
    // Dirty upper halves include signaling NaNs. Only four lanes contribute flags.
    constexpr Words lhs{0x40400000, 0xc0000000, 0x3f800000, 0x40800000,
                        0x7f800001, 0x7f800000, 1, 0xff800000};
    constexpr Words rhs{0x40000000, 0x40a00000, 0x3f800000, 0x40000000,
                        0x7f800002, 0, 1, 0xff800000};
    auto trial = [&](uint8_t opcode, Words expected) {
        for (bool memory : {false, true}) for (bool crosses : {false, true}) {
            if (!memory && crosses) continue;
            // Register form aliases the right operand, e.g. vmulps %xmm0,%xmm2,%xmm0.
            // VEX3 memory form addresses -8(%rsi,%rax,4) at the end of the page.
            auto cpu = program({
                0xc5, 0xfe, 0x6f, 0x07,       // vmovdqu (%rdi),%ymm0
                0xc5, 0xfe, 0x6f, 0x57, 0x20, // vmovdqu 32(%rdi),%ymm2
            });
            const std::vector<uint8_t> op = memory
                ? std::vector<uint8_t>{0xc4, 0xe1, 0x68, opcode, 0x44, 0x86, 0xf8}
                : std::vector<uint8_t>{0xc5, 0xe8, opcode, 0xc0};
            cpu->write(code + 9, op);
            constexpr uint8_t stores[]{
                0xc5, 0xfe, 0x7f, 0x07,       // vmovdqu %ymm0,(%rdi)
                0xc5, 0xfe, 0x7f, 0x57, 0x20, // vmovdqu %ymm2,32(%rdi)
                0x0f, 0xae, 0x5f, 0x40, 0xcc, // stmxcsr 64(%rdi)
            };
            cpu->write(code + 9 + op.size(), stores);
            if (guarded) enable_native_instruction_guard(*cpu);
            const auto dst = memory ? Words{0x40e00000, 11, 12, 13, 14, 15, 16, 17} : rhs;
            cpu->write(data, std::bit_cast<Ymm>(dst));
            cpu->write(data + 32, std::bit_cast<Ymm>(lhs));
            const auto operand = std::bit_cast<Ymm>(rhs);
            cpu->write(edge - 16, std::span(operand).first(16));
            const auto id = cpu->create({.rip = code, .rax = 5, .rdi = data, .rsi = edge - 28 + crosses});
            const auto step = run(*cpu, id, 3);
            if (crosses) {
                check(step.reason == Reason::fault && step.state.rip == code + 9 &&
                      step.detail == "read_unmapped" && step.fault_address == edge - 15 &&
                      cpu->scalar_args(id)[0] == 7.f, "packed XMM m128 fault");
                continue;
            }
            check(step.reason == Reason::budget && step.state.rip == code + 9 + op.size(),
                  "packed XMM instruction budget");
            check(run(*cpu, id).reason == Reason::service, "packed XMM resume");
            check(read(*cpu, data) == std::bit_cast<Ymm>(expected), "packed XMM result or upper clearing");
            check(read(*cpu, data + 32) == std::bit_cast<Ymm>(lhs), "packed XMM changed lhs");
            check(std::bit_cast<Words>(read(*cpu, data + 64))[0] == 0x1f80, "packed XMM inactive flags");
        }
    };
    trial(0x59, {0x40c00000, 0xc1200000, 0x3f800000, 0x41000000}); // 6, -10, 1, 8
    trial(0x58, {0x40a00000, 0x40400000, 0x40000000, 0x40c00000}); // 5, 3, 2, 6
    trial(0x5c, {0x3f800000, 0xc0e00000, 0, 0x40000000});          // 1, -7, 0, 2

    // Keep a pre-existing divide-by-zero flag, add invalid in lane 2 and inexact in lane 3.
    auto cpu = program({
        0xc5, 0xfe, 0x6f, 0x07,
        0xc5, 0xfe, 0x6f, 0x57, 0x20,
        0x0f, 0xae, 0x57, 0x40, // ldmxcsr 64(%rdi)
        0xc5, 0xe8, 0x59, 0xc0,
        0xc5, 0xfe, 0x7f, 0x07,
        0x0f, 0xae, 0x5f, 0x40, 0xcc,
    });
    if (guarded) enable_native_instruction_guard(*cpu);
    cpu->write(data, std::bit_cast<Ymm>(Words{0, 0, 0, 0x3f800001, 1, 2, 3, 4}));
    cpu->write(data + 32, std::bit_cast<Ymm>(Words{0, 0, 0x7f800000, 0x3f800001}));
    cpu->write(data + 64, std::bit_cast<Ymm>(Words{0x1f84}));
    const auto id = cpu->create({.rip = code, .rdi = data});
    check(run(*cpu, id).reason == Reason::service &&
          read(*cpu, data) == std::bit_cast<Ymm>(Words{0, 0, 0xffc00000, 0x3f800002}) &&
          std::bit_cast<Words>(read(*cpu, data + 64))[0] == 0x1fa5, "packed XMM sticky flags");
}

void scalar_minmax_rhs_alias(bool guarded, bool maximum) {
    const Words left{std::bit_cast<uint32_t>(maximum ? 100.f : 3.f),
                     0x7f800001, 0x80000000, 0xff800000, 1, 2, 3, 4};
    const Words right{std::bit_cast<uint32_t>(maximum ? 3.f : 100.f),
                      0x40000000, 0x40400000, 0x40800000, 5, 6, 7, 8};
    const Words expected{left[0], left[1], left[2], left[3], 0, 0, 0, 0};
    auto cpu = program({
        0xc5,0xfe,0x6f,0x07,       // vmovdqu ymm0, [rdi]
        0xc5,0xfe,0x6f,0x4f,32,    // vmovdqu ymm1, [rdi+32]
        0x0f,0xae,0x57,64,         // ldmxcsr [rdi+64]
        0xc5,0xfa,uint8_t(maximum ? 0x5f : 0x5d),0xc9, // vmaxss/vminss xmm1, xmm0, xmm1
        0xc5,0xfe,0x7f,0x07,
        0xc5,0xfe,0x7f,0x4f,32,0xcc,
    });
    if (guarded) enable_native_instruction_guard(*cpu);
    enable_scoped_vdivss(*cpu);
    cpu->write(data, std::bit_cast<Ymm>(left));
    cpu->write(data+32, std::bit_cast<Ymm>(right));
    cpu->write(data+64, std::bit_cast<Ymm>(Words{0x1f84}));
    const auto id = cpu->create({.rip=code,.rdi=data});
    check(run(*cpu,id).reason == Reason::service, "scalar min/max did not retire");
    const auto actual = std::bit_cast<Words>(read(*cpu,data+32));
    if (actual[0] != expected[0]) {
        std::cerr << (maximum ? "VMAXSS 100,3" : "VMINSS 3,100")
                  << " returned " << std::bit_cast<float>(actual[0]) << '\n';
        throw std::runtime_error("scalar min/max low lane");
    }
    check(actual == expected && cpu->jump_state(id).mxcsr == 0x1f84 &&
          read(*cpu,data) == std::bit_cast<Ymm>(left),
          "scalar min/max merge, upper zeroing, source and sticky MXCSR");
}

void scalar_minmax_memory(bool guarded, bool maximum) {
    constexpr uint64_t edge = data + page - 4;
    constexpr uint32_t sign = 0x80000000u, one = 0x3f800000u;
    constexpr uint32_t qnan = 0x7fc12345u, snan = 0xff800123u;
    auto cpu = program({
        0xc5,0xfe,0x6f,0x07,       // vmovdqu ymm0, [rdi]
        0xc5,0xfe,0x6f,0x4f,32,    // vmovdqu ymm1, [rdi+32]
        0x0f,0xae,0x57,64,         // ldmxcsr [rdi+64]
        0xc4,0xe1,0x7a,uint8_t(maximum ? 0x5f : 0x5d),0x0e, // vmaxss/vminss xmm1, xmm0, [rsi]
        0xc5,0xfe,0x7f,0x4f,32,0xcc,
    });
    if (guarded) enable_native_instruction_guard(*cpu);
    enable_scoped_vdivss(*cpu);
    auto trial = [&](uint32_t lhs, uint32_t rhs, uint32_t mode, uint32_t expected,
                     uint32_t raised, bool reject = false) {
        const Words old{one, 21, 22, 23, 24, 25, 26, 27};
        cpu->write(data, std::bit_cast<Ymm>(Words{lhs, snan, 12, 13, 14, 15, 16, 17}));
        cpu->write(data+32, std::bit_cast<Ymm>(old));
        cpu->write(data+64, std::bit_cast<Ymm>(Words{mode}));
        cpu->write(edge, std::bit_cast<std::array<uint8_t,4>>(rhs));
        const auto id = cpu->create({.rip=code, .rdi=data, .rsi=edge});
        const auto step = run(*cpu,id);
        if (reject) {
            check(step.reason == Reason::fault && step.state.rip == code+13 &&
                  step.detail == "unsupported_scoped_ss_mxcsr" && cpu->jump_state(id).mxcsr == mode &&
                  std::bit_cast<uint32_t>(cpu->scalar_args(id)[0]) == lhs &&
                  std::bit_cast<uint32_t>(cpu->scalar_args(id)[1]) == old[0] &&
                  read(*cpu,data+32) == std::bit_cast<Ymm>(old), "unmasked scalar min/max mutated state");
            return;
        }
        check(step.reason == Reason::service && cpu->jump_state(id).mxcsr == (mode | raised) &&
              read(*cpu,data+32) == std::bit_cast<Ymm>(Words{expected, snan, 12, 13}),
              "VEX3 scalar min/max page-edge m32, lane merge and MXCSR");
    };
    trial(0, sign, 0x1f84, sign, 0);
    trial(sign, 0, 0x1f84, 0, 0);
    trial(qnan, one, 0x1f84, one, 1);
    trial(one, snan, 0x1f84, snan, 1);
    trial(0, sign|1, 0x1fc4, sign, 0); // DAZ creates a signed-zero tie.
    trial(maximum ? 1 : sign|1, 0, 0x1fc4, 0, 0);
    const auto subnormal = maximum ? 1u : sign|1;
    trial(0, subnormal, 0x9f84, subnormal, 2); // FTZ does not flush a selected operand.
    trial(0, snan, 0x1f04, 0, 0, true);
}

void scalar_double_extrema(bool guarded, bool maximum, bool memory) {
    using Lanes = std::array<uint64_t, 4>;
    constexpr uint64_t edge = data + page - 8;
    constexpr uint64_t sign = 1ull << 63, one = std::bit_cast<uint64_t>(1.0);
    constexpr uint64_t qnan = 0x7ff8123456789abcull, snan = 0xfff0123456789abcull;
    auto cpu = program({
        0xc5,0xfe,0x6f,0x07,       // vmovdqu ymm0, [rdi]
        0xc5,0xfe,0x6f,0x4f,32,    // vmovdqu ymm1, [rdi+32]
        0x0f,0xae,0x57,64,         // ldmxcsr [rdi+64]
    });
    const auto opcode = uint8_t(maximum ? 0x5f : 0x5d);
    // VEX2 destination aliases RHS, or VEX3 m64 at the last aligned address.
    const uint8_t reg[]{0xc5,0xfb,opcode,0xc9};
    const uint8_t mem[]{0xc4,0xe1,0x7b,opcode,0x0e};
    const std::span<const uint8_t> instruction = memory ? std::span<const uint8_t>(mem)
                                                       : std::span<const uint8_t>(reg);
    constexpr uint8_t tail[]{0xc5,0xfe,0x7f,0x07, 0xc5,0xfe,0x7f,0x4f,32,0xcc};
    cpu->write(code+13, instruction);
    cpu->write(code+13+instruction.size(), tail);
    if (guarded) enable_native_instruction_guard(*cpu);
    enable_scoped_vdivss(*cpu);
    auto trial = [&](uint64_t lhs, uint64_t rhs, uint32_t mode, uint64_t expected,
                     uint32_t raised, bool reject = false) {
        const Lanes left{lhs, snan, 12, 13}, old{memory ? one : rhs, 21, 22, 23};
        cpu->write(data, std::bit_cast<Ymm>(left));
        cpu->write(data+32, std::bit_cast<Ymm>(old));
        cpu->write(data+64, std::bit_cast<Ymm>(Words{mode}));
        cpu->write(edge, std::bit_cast<std::array<uint8_t,8>>(rhs));
        const auto id = cpu->create({.rip=code, .rdi=data, .rsi=edge});
        const auto step = run(*cpu,id);
        if (reject) {
            check(step.reason == Reason::fault && step.state.rip == code+13 &&
                  step.detail == "unsupported_double_mxcsr" && cpu->jump_state(id).mxcsr == mode &&
                  std::bit_cast<uint64_t>(cpu->double_arg(id)) == lhs &&
                  std::bit_cast<uint64_t>(cpu->double_arg(id,1)) == old[0] &&
                  read(*cpu,data+32) == std::bit_cast<Ymm>(old), "unmasked scalar double min/max");
            return;
        }
        check(step.reason == Reason::service && cpu->jump_state(id).mxcsr == (mode | raised) &&
              read(*cpu,data) == std::bit_cast<Ymm>(left) &&
              read(*cpu,data+32) == std::bit_cast<Ymm>(Lanes{expected, snan, 0, 0}),
              "scalar double min/max, lane merge, source and MXCSR");
    };
    trial(one, one+1, 0x1f84, maximum ? one+1 : one, 0);
    trial(sign|one, sign|(one+1), 0x1f84, maximum ? sign|one : sign|(one+1), 0);
    trial(0, sign, 0x1f84, sign, 0);
    trial(sign, 0, 0x1f84, 0, 0);
    trial(qnan, one, 0x1f84, one, 1);
    trial(one, snan, 0x1f84, snan, 1);
    trial(0, sign|1, 0x1fc4, sign, 0);
    const auto subnormal = maximum ? 1ull : sign|1;
    trial(subnormal, 0, 0x1fc4, 0, 0);
    trial(0, subnormal, 0x9f84, subnormal, 2);
    trial(0, snan, 0x1f04, 0, 0, true);
}

void scalar_less_equal(bool guarded) {
    constexpr uint32_t one = 0x3f800000, sign = 0x80000000, snan = 0x7f800001;
    constexpr uint64_t edge = data+page-4;
    for (bool memory : {false,true}) {
        auto cpu = program({
            0xc5,0xfe,0x6f,0x0f, 0xc5,0xfe,0x6f,0x57,32, 0xc5,0xfe,0x6f,0x47,64,
            0x0f,0xae,0x57,96,
            // VCMPLESS xmm0, xmm1, xmm2 / [rsi] with ignored high immediate bits.
            uint8_t(memory ? 0xc4 : 0x90), uint8_t(memory ? 0xe1 : 0xc5), 0xf2,
            0xc2, uint8_t(memory ? 0x06 : 0xc2), uint8_t(memory ? 0xe2 : 2),
            0xc5,0xfe,0x7f,0x47,64, 0xcc});
        if (guarded) enable_native_instruction_guard(*cpu);
        if (memory) enable_scoped_vdivss(*cpu);
        auto trial = [&](uint32_t lhs, uint32_t rhs, uint32_t mode, uint32_t mask,
                         uint32_t flags, bool reject = false) {
            constexpr Words old{0x40400000,21,22,23,24,25,26,27};
            cpu->write(data,std::bit_cast<Ymm>(Words{lhs,snan,12,13,14,15,16,17}));
            cpu->write(data+32,std::bit_cast<Ymm>(Words{rhs,1,2,3}));
            cpu->write(data+64,std::bit_cast<Ymm>(old));
            cpu->write(data+96,std::bit_cast<Ymm>(Words{mode}));
            cpu->write(edge,std::bit_cast<std::array<uint8_t,4>>(rhs));
            const auto id = cpu->create({.rip=code,.rdi=data,.rsi=edge});
            const auto step = run(*cpu,id);
            if (reject) {
                check(step.reason == Reason::fault && step.detail == "unsupported_scoped_ss_mxcsr" &&
                      cpu->jump_state(id).mxcsr == mode &&
                      std::bit_cast<uint32_t>(cpu->scalar_args(id)[0]) == old[0] &&
                      read(*cpu,data+64) == std::bit_cast<Ymm>(old), "VCMPLESS unmasked exception");
                return;
            }
            check(step.reason == Reason::service && cpu->jump_state(id).mxcsr == (mode | flags) &&
                  read(*cpu,data+64) == std::bit_cast<Ymm>(Words{mask,snan,12,13}),
                  "VCMPLESS predicate, source merge or MXCSR");
        };
        trial(0,one,0x1f84,UINT32_MAX,0);
        trial(one,0,0x1f80,0,0);
        trial(0,sign,0xff80,UINT32_MAX,0);
        trial(0x7fc00001,one,0x1f84,0,1);
        trial(one,snan,0x1f80,0,1);
        trial(1,0,0x9f80,0,2);
        trial(1,0,0x1fc0,UINT32_MAX,0);
        trial(0,snan,0x1f00,0,0,true);
    }
}

void xmm_compare_logic(bool guarded) {
    constexpr uint32_t one = 0x3f800000, two = 0x40000000, nan = 0x7fc00012, sign = 0x80000000;
    // Distinct first source, old destination and RHS. Upper signaling
    // NaNs must neither survive the VEX.128 write nor raise invalid.
    constexpr Words a{one,two,0,nan,0x7f800001}, b{two,one,sign,one,0x7f800001};
    constexpr Words poison{0x40400000,0x40400000,one,0,1,2,3,4};
    auto trial = [&](uint8_t opcode, uint8_t imm, Words expected, uint32_t flags) {
        for (bool memory : {false,true}) {
            // VEX2 xmm0, xmm1, xmm2 or VEX3 xmm0, xmm1, [rsi].
            auto cpu = program({
                0xc5,0xfe,0x6f,0x0f, 0xc5,0xfe,0x6f,0x57,32, 0xc5,0xfe,0x6f,0x47,64,
                0x0f,0xae,0x57,96,
                uint8_t(memory ? 0xc4 : 0x90), uint8_t(memory ? 0xe1 : 0xc5), 0xf0,
                opcode, uint8_t(memory ? 0x06 : 0xc2), uint8_t(opcode == 0xc2 ? imm : 0x90),
                0xc5,0xfe,0x7f,0x47,64, 0xcc});
            if (guarded) enable_native_instruction_guard(*cpu);
            if (memory) enable_scoped_vdivss(*cpu);
            const uint32_t controls = memory ? 0xffc0 : 0x1f80;
            cpu->write(data,std::bit_cast<Ymm>(a));
            cpu->write(data+32,std::bit_cast<Ymm>(b));
            cpu->write(data+64,std::bit_cast<Ymm>(poison));
            cpu->write(data+96,std::bit_cast<Ymm>(Words{controls}));
            const auto id = cpu->create({.rip=code,.rdi=data,.rsi=data+32});
            check(run(*cpu,id).reason == Reason::service &&
                  cpu->jump_state(id).mxcsr == (controls | flags) &&
                  read(*cpu,data+64) == std::bit_cast<Ymm>(expected),
                  "VEX.128 packed compare/logic source, upper lanes or MXCSR");
        }
    };
    trial(0x55,0,{~one & two, ~two & one, sign, ~nan & one},0);
    trial(0x56,0,{one | two, two | one, sign, nan | one},0);
    trial(0x5d,0,{one,one,sign,one},1);
    trial(0x5f,0,{two,two,sign,one},1);
    trial(0xc2,0,{0,0,UINT32_MAX,0},0);
    trial(0xc2,1,{UINT32_MAX,0,0,0},1);
    trial(0xc2,0xe2,{UINT32_MAX,0,UINT32_MAX,0},1);
    trial(0xc2,4,{UINT32_MAX,UINT32_MAX,0,UINT32_MAX},0);
}

void packed_minps(bool guarded) {
    constexpr uint32_t sign = 0x80000000u, one = 0x3f800000u, two = 0x40000000u;
    constexpr uint32_t qnan = 0x7fc12345u, snan = 0xff800123u;
    const Words left {one, sign|one, sign, 0, qnan, one, sign|two, two};
    const Words right{two, sign|two, 0, sign, sign|one, snan, one, one};
    const Words want {one, sign|two, 0, sign, sign|one, snan, sign|two, one};
    auto cpu = program({
        0xc5,0xfe,0x6f,0x3f,       // vmovdqu ymm7, [rdi]
        0xc5,0x7e,0x6f,0x67,32,    // vmovdqu ymm12, [rdi+32]
        0x0f,0xae,0x57,64,         // ldmxcsr [rdi+64]
        0xc4,0xc1,0x44,0x5d,0xfc, // vminps ymm7, ymm7, ymm12
        0xc5,0xfe,0x7f,0x3f,
        0xc5,0x7e,0x7f,0x67,32,0xcc,
    });
    if (guarded) enable_native_instruction_guard(*cpu);
    enable_scoped_vdivss(*cpu);
    cpu->write(data,std::bit_cast<Ymm>(left));
    cpu->write(data+32,std::bit_cast<Ymm>(right));
    cpu->write(data+64,std::bit_cast<Ymm>(Words{0x1f84}));
    const auto id = cpu->create({.rip=code,.rdi=data});
    check(run(*cpu,id).reason == Reason::service && cpu->jump_state(id).mxcsr == 0x1f85 &&
          read(*cpu,data) == std::bit_cast<Ymm>(want) &&
          read(*cpu,data+32) == std::bit_cast<Ymm>(right),
          "VMINPS YMM signed zero ties, NaN source bits, high lanes and sticky MXCSR");
}

void packed_float_lanes(bool guarded) {
    auto cpu = program({
        0xc5, 0xfe, 0x6f, 0x0f,       // vmovdqu (%rdi), ymm1
        0xc5, 0xfc, 0x5b, 0xc9,       // vcvtdq2ps ymm1, ymm1
        0xc5, 0xf4, 0x59, 0x57, 32,   // vmulps 32(%rdi), ymm1, ymm2
        0xc5, 0xec, 0x58, 0x57, 32,   // vaddps 32(%rdi), ymm2, ymm2
        0xc5, 0xec, 0x5c, 0xd9,       // vsubps ymm1, ymm2, ymm3
        0xc5, 0xe4, 0xc2, 0xe1, 0xe1, // high bits ignored, vcmpltps ymm1, ymm3, ymm4
        0xc5, 0xe4, 0x5f, 0xd9,       // vmaxps ymm1, ymm3, ymm3
        0xc5, 0xfe, 0x5b, 0xdb,       // vcvttps2dq ymm3, ymm3
        0xc5, 0xfe, 0x7f, 0x5f, 64,
        0xc5, 0xfe, 0x7f, 0x67, 96,
        0x0f, 0xae, 0x1f, 0xcc,       // stmxcsr (%rdi)

    });
    if (guarded) enable_native_instruction_guard(*cpu);
    const std::array<int32_t, 8> input{-9,-4,-1,0,1,2,3,8};
    const std::array<float, 8> scale{0.5f,2,3,-0.5f,2,1,1.5f,2.5f};
    cpu->write(data, std::bit_cast<Ymm>(input));
    cpu->write(data + 32, std::bit_cast<Ymm>(scale));
    const auto id = cpu->create({.rip = code, .rdi = data});
    check(run(*cpu, id).reason == Reason::service, "packed arithmetic stopped");
    check((read(*cpu, data)[0] & 0x3f) == 32, "packed conversion precision flag");
    const auto output = std::bit_cast<std::array<int32_t, 8>>(read(*cpu, data + 64));
    const auto mask = std::bit_cast<std::array<uint32_t, 8>>(read(*cpu, data + 96));
    for (size_t i = 0; i < input.size(); ++i) {
        const float a = float(input[i]), b = scale[i] * (a + 1) - a;
        check(output[i] == int32_t(std::max(a, b)) && mask[i] == (b < a ? UINT32_MAX : 0),
              "packed arithmetic lane mismatch");
    }
}

void aligned_integer_moves() {
    const auto bits = pattern(173);
    for (bool guarded : {false, true}) {
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x0f,       // vmovdqu (%rdi), %ymm1
            0xc5, 0xfd, 0x6f, 0xd1,       // vmovdqa %ymm1, %ymm2
            0xc5, 0xfd, 0x7f, 0xd3,       // vmovdqa %ymm2, %ymm3
            0xc5, 0xfd, 0x6f, 0xdb,       // vmovdqa %ymm3, %ymm3
            0xc5, 0x7d, 0x6f, 0xcb,       // vmovdqa %ymm3, %ymm9
            0xc4, 0x41, 0x7d, 0x7f, 0xca, // vmovdqa %ymm9, %ymm10
            0xc5, 0x7e, 0x7f, 0x57, 0x20, // vmovdqu %ymm10, 32(%rdi)
            0xc5, 0xfe, 0x7f, 0x4f, 0x40, // vmovdqu %ymm1, 64(%rdi)
            0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data, bits);
        auto id = cpu->create({.rip = code, .rdi = data});
        const auto before = run(*cpu, id, 6);
        check(before.reason == Reason::budget && before.state.rip == code + 25,
              "VMOVDQA register lengths");
        check(run(*cpu, id).trap_pc == code + 35 && read(*cpu, data + 32) == bits &&
              read(*cpu, data + 64) == bits, "VMOVDQA register directions, alias and high registers");
    }
    auto cpu = program({
        0xc5, 0xfd, 0x6f, 0x4c, 0x8f, 0xe0, // vmovdqa -32(%rdi,%rcx,4), %ymm1
        0xc5, 0xfd, 0x7f, 0x0a,             // vmovdqa %ymm1, (%rdx)
        0xcc,
    });
    const auto last = data + page - 32;
    cpu->write(last, bits);
    auto move = [&](uint64_t from, uint64_t to) {
        return run(*cpu, cpu->create({.rip = code, .rdi = from, .rdx = to, .rcx = 8}));
    };
    check(move(last, data).trap_pc == code + 10 && read(*cpu, data) == bits, "VMOVDQA aligned SIB");
    const auto poison = pattern(57);
    cpu->map(source, page, 4);
    for (bool store : {false, true}) {
        cpu->write(data + 16, poison);
        const auto fault = store ? move(last, data + 16) : move(data + 16, data + 64);
        check(fault.reason == Reason::fault && fault.detail == "unaligned_vmovdqa" &&
              fault.fault_address == data + 16 && fault.state.rip == code + (store ? 6 : 0) &&
              read(*cpu, data + 16) == poison && read(*cpu, data + 64) == Ymm{},
              "VMOVDQA requires full 32-byte alignment");
    }
    const auto denied = move(last, source);
    check(denied.reason == Reason::fault && denied.detail == "write_protected" &&
          denied.state.rip == code + 6 && denied.fault_address == source && read(*cpu, source) == Ymm{},
          "VMOVDQA protected store");
}

void signed_dword_shifts(bool guarded) {
    constexpr Words input{0x80000000, 0x7fffffff, 2, UINT32_MAX, 0, 0x80000001, 3, 0xc0000000};
    for (bool wide : {false, true}) {
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x07,
            0xc4, 0xe2, uint8_t(wide ? 0x7d : 0x79), 0x46, 0x05, 0x33, 0x10, 0, 0,
            0xc5, 0xfe, 0x7f, 0x47, 32,
            0xc5, uint8_t(wide ? 0xfd : 0xf9), 0x72, 0xe0, 255,
            0xc5, 0xfe, 0x7f, 0x07, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data, std::bit_cast<Ymm>(input));
        cpu->write(data + 64, std::bit_cast<Ymm>(Words{1, 31, 0, 65, 2, 30, 0, 256}));
        auto id = cpu->create({.rip = code, .rdi = data});
        constexpr auto m = UINT32_MAX;
        const Words shifted{0xc0000000, 0, 2, m, 0, wide ? m - 1 : 0, wide ? 3u : 0, wide ? m : 0};
        const Words signs{m, 0, 0, m, 0, wide ? m : 0, 0, wide ? m : 0};
        check(run(*cpu, id).reason == Reason::service &&
              read(*cpu, data + 32) == std::bit_cast<Ymm>(shifted) &&
              read(*cpu, data) == std::bit_cast<Ymm>(signs), "VPSRAVD RIP and VPSRAD overshift");
    }
}

void unsigned_word_minimum(bool guarded) {
    using Halfwords = std::array<uint16_t, 16>;
    constexpr Halfwords a{0, 0xffff, 0x8000, 0x7fff, 0x100, 0xff, 1, 0x8001,
                          9, 0x8100, 0xff01, 0x1234, 0x7777, 0x8000, 0xfffe, 0xffff};
    constexpr Halfwords b{0xffff, 1, 0x7fff, 0x8000, 0xff, 0x100, 1, 0x8000,
                          8, 0x7f00, 0xff02, 0xfedc, 0x7777, 0xffff, 2, 0};
    const auto lhs = std::bit_cast<Ymm>(a), rhs = std::bit_cast<Ymm>(b);
    for (bool wide : {false, true}) {
        const uint8_t vex = wide ? 0x7d : 0x79;
        const size_t width = wide ? 32 : 16;
        const auto edge = data + page - width;
        Halfwords lanes{};
        for (size_t i = 0; i < width / 2; ++i) lanes[i] = std::min(a[i], b[i]);
        const auto expected = std::bit_cast<Ymm>(lanes);
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x07,
            0xc5, 0xfe, 0x6f, 0x4f, 32,
            0xc4, 0xe2, vex, 0x3a, 0xc9,             // vpminuw v1, v0, v1
            0xc5, 0xfe, 0x7f, 0x4f, 64,
            0xc4, 0xe2, vex, 0x3a, 0x44, 0x8a, 0xf8, // vpminuw v0, v0, [rdx+rcx*4-8]
            0xc5, 0xfe, 0x7f, 0x47, 96, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data, lhs);
        cpu->write(data + 32, rhs);
        cpu->write(edge, std::span(rhs).first(width));
        auto start = [&](uint64_t at) {
            return cpu->create({.rip = code, .rdi = data, .rdx = at - 4, .rcx = 3});
        };
        check(run(*cpu, start(edge)).reason == Reason::service &&
              read(*cpu, data + 64) == expected && read(*cpu, data + 96) == expected,
              "VPMINUW unsigned lanes, source aliases and upper clearing");
        cpu->write(data + 96, lhs);
        const auto fault = run(*cpu, start(edge + 1));
        check(fault.reason == Reason::fault && fault.state.rip == code + 19 &&
              fault.detail == "read_unmapped" && fault.fault_address == edge + 1 &&
              read(*cpu, data + 96) == lhs, "VPMINUW short indexed operand");
    }
}

void blend_byte_mask_alias(bool guarded) {
    const auto lhs = pattern(1), rhs = pattern(101);
    constexpr std::array<uint8_t, 8> signs{0, 0x80, 0x7f, 0xff, 1, 0xfe, 0x81, 0x40};
    Ymm mask{};
    for (size_t i = 0; i < mask.size(); ++i)
        mask[i] = signs[i % signs.size()] ^ (i < 16 ? 0 : 0x80);
    for (bool wide : {false, true}) {
        const uint8_t vex = wide ? 0x7d : 0x79;
        const size_t width = wide ? 32 : 16;
        const auto edge = data + page - width;
        Ymm expected{};
        for (size_t i = 0; i < width; ++i) expected[i] = mask[i] & 0x80 ? rhs[i] : lhs[i];
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x07,
            0xc5, 0xfe, 0x6f, 0x4f, 32,
            0xc5, 0x7e, 0x6f, 0x57, 64,                    // ymm10 = mask
            0xc4, 0x63, vex, 0x4c, 0xd1, 0xa7,             // vpblendvb v10, v0, v1, v10
            0xc5, 0x7e, 0x7f, 0x57, 96,
            0xc5, 0x7e, 0x6f, 0x57, 64,
            0xc4, 0x63, vex, 0x4c, 0x54, 0x8a, 0xf8, 0xad, // v10, v0, [rdx+rcx*4-8], v10
            0xc5, 0x7e, 0x7f, 0x97, 128, 0, 0, 0, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data, lhs);
        cpu->write(data + 32, rhs);
        cpu->write(data + 64, mask);
        cpu->write(edge, std::span(rhs).first(width));
        auto start = [&](uint64_t at) {
            return cpu->create({.rip = code, .rdi = data, .rdx = at - 4, .rcx = 3});
        };
        check(run(*cpu, start(edge)).reason == Reason::service &&
              read(*cpu, data + 96) == expected && read(*cpu, data + 128) == expected,
              "VPBLENDVB high mask alias, byte signs, ignored low nibble and upper clearing");
        cpu->write(data + 128, mask);
        const auto fault = run(*cpu, start(edge + 1));
        check(fault.reason == Reason::fault && fault.state.rip == code + 30 &&
              fault.detail == "read_unmapped" && fault.fault_address == edge + 1 &&
              read(*cpu, data + 128) == mask, "VPBLENDVB short indexed operand");
    }
}

void packed_byte_equality(bool guarded) {
    const auto lhs = pattern(211);
    auto rhs = lhs;
    for (unsigned i : {0u, 3u, 7u, 14u, 16u, 19u, 23u, 30u}) rhs[i] ^= 0x80;
    for (bool wide : {false, true}) {
        const size_t width = wide ? 32 : 16;
        const auto edge = data + page - width;
        Ymm expected{};
        for (size_t i = 0; i < width; ++i) expected[i] = lhs[i] == rhs[i] ? 0xff : 0;
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x07, // vmovdqu ymm0, [rdi]
            0xc5, 0xfe, 0x6f, 0x4f, 32,
            0xc5, uint8_t(wide ? 0xfd : 0xf9), 0x74, 0xc9, // vpcmpeqb v1, v0, v1
            0xc5, 0xfe, 0x7f, 0x4f, 64,
            0xc4, 0xe1, uint8_t(wide ? 0xfd : 0xf9), 0x74, 0x44, 0x8a, 0xf8, // v0, v0, [rdx+rcx*4-8]
            0xc5, 0xfe, 0x7f, 0x47, 96, 0xcc
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data, lhs);
        cpu->write(data + 32, rhs);
        cpu->write(edge, std::span(rhs).first(width));
        auto start = [&](uint64_t at) {
            return cpu->create({.rip = code, .rdi = data, .rdx = at - 4, .rcx = 3});
        };
        const auto result = run(*cpu, start(edge));
        check(result.reason == Reason::service && result.trap_pc == code + 30 &&
              read(*cpu, data + 64) == expected && read(*cpu, data + 96) == expected,
              "VPCMPEQB byte masks, aliased sources and VEX upper clearing");
        cpu->write(data + 96, lhs);
        const auto id = start(edge + 1);
        const auto fault = run(*cpu, id);
        check(fault.reason == Reason::fault && fault.detail == "read_unmapped" &&
              fault.state.rip == code + 18 && fault.fault_address == edge + 1 &&
              read(*cpu, data + 96) == lhs &&
              std::bit_cast<uint32_t>(cpu->scalar_args(id)[0]) == std::bit_cast<std::array<uint32_t, 8>>(lhs)[0],
              "VPCMPEQB truncated memory operand preserves destination");
    }
}

void packed_byte_add_memory(bool guarded) {
    constexpr Ymm lhs{255, 0, 128, 63, 127, 255, 1, 2, 0, 1, 2, 3, 4, 5, 6, 255,
                      17, 18, 19, 20, 21, 22, 23, 24, 240, 241, 242, 243, 244, 245, 246, 247};
    constexpr Ymm rhs{1, 0, 128, 1, 1, 255, 255, 254, 9, 8, 7, 6, 5, 4, 3, 1,
                      1, 2, 3, 4, 5, 6, 7, 8, 16, 16, 16, 16, 16, 16, 16, 16};
    constexpr auto end = data + page;
    for (bool wide : {false, true}) {
        auto cpu = program({
            0x48, 0x89, 0xf3,                     // mov rbx, rsi
            0xc5, 0xfe, 0x6f, 0x07,               // vmovdqu ymm0, [rdi]
            0xc5, uint8_t(wide ? 0xfd : 0xf9), 0xfc, 0x04, 0x1a, // vpaddb v0, v0, [rdx+rbx]
            0xc5, 0xfe, 0x7f, 0x47, 32, 0xcc
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        const size_t width = wide ? 32 : 16;
        Ymm expected{};
        for (size_t i = 0; i < width; ++i) expected[i] = uint8_t(lhs[i] + rhs[i]);
        auto start = [&](uint64_t address) {
            return cpu->create({.rip=code, .rdi=data, .rsi=13, .rdx=address - 13});
        };
        cpu->write(data, lhs);
        for (auto address : {data + 99, end - width}) {
            cpu->write(address, std::span(rhs).first(width));
            cpu->write(data + 32, pattern(33));
            auto id = start(address);
            const auto step = run(*cpu, id, 3);
            check(step.reason == Reason::budget && step.state.rip == code + 12, "VPADDB SIB length");
            check(run(*cpu, id).reason == Reason::service && read(*cpu, data + 32) == expected,
                  "VPADDB byte wrap and upper clearing");
        }
        const auto short_operand = end - width + 1;
        const auto id = start(short_operand);
        const auto fault = run(*cpu, id);
        check(fault.reason == Reason::fault && fault.state.rip == code + 7 &&
              fault.detail == "read_unmapped" && fault.fault_address == short_operand &&
              std::bit_cast<uint32_t>(cpu->scalar_args(id)[0]) == 0x3f8000ff,
              "VPADDB short operand changed destination or fault site");
    }
}

void unsigned_dword_products(bool guarded) {
    // W=1, with extended registers in the destination, first source and SIB.
    constexpr Words lhs{0x80000000, 17, UINT32_MAX, 19, 0x80000001, 23, 0, 29};
    constexpr Words rhs{2, 7, 3, 11, UINT32_MAX, 13, UINT32_MAX, 17};
    constexpr auto end = data + page;
    for (bool wide : {false, true}) {
        auto cpu = program({
            0xc5, 0x7e, 0x6f, 0x0f, // vmovdqu (%rdi), ymm9
            0xc4, 0x01, uint8_t(wide ? 0xb5 : 0xb1), 0xf4, 0x4c, 0x48, 5,
            // vpmuludq 5(%r8,%r9,2), xmm9/ymm9, xmm9/ymm9
            0xc5, 0x7e, 0x7f, 0x4f, 32, 0xcc
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        const auto bytes = std::bit_cast<Ymm>(rhs);
        const size_t width = wide ? 32 : 16;
        auto start = [&](uint64_t address) {
            return cpu->create({.rip=code, .rdi=data, .r8=address - 11, .r9=3});
        };
        cpu->write(data, std::bit_cast<Ymm>(lhs));
        const Words expected{0, 1, 0xfffffffd, 2, wide ? 0x7fffffffu : 0u,
                             wide ? 0x80000000u : 0u, 0, 0};
        for (auto address : {end - width, data + 99}) {
            cpu->write(address, std::span(bytes).first(width));
            auto id = start(address);
            const auto step = run(*cpu, id, 2);
            check(step.reason == Reason::budget && step.state.rip == code + 11, "VPMULUDQ SIB length");
            check(run(*cpu, id).reason == Reason::service &&
                  read(*cpu, data + 32) == std::bit_cast<Ymm>(expected), "VPMULUDQ WIG and SIB");
        }
        const auto short_operand = end - width + 1;
        const auto fault = run(*cpu, start(short_operand));
        check(fault.reason == Reason::fault && fault.state.rip == code + 4 &&
              fault.detail == "read_unmapped" && fault.fault_address == short_operand,
              "VPMULUDQ full memory width");
    }
}

void variable_qword_shifts(bool guarded) {
    using Quads = std::array<uint64_t, 4>;
    constexpr Quads values{0x8123456789abcdef, 3, UINT64_MAX, 5};
    constexpr Quads counts{4, 0x100, 64, 0};
    for (bool wide : {false, true}) {
        const uint8_t vex = wide ? 0xf5 : 0xf1;
        const size_t width = wide ? 32 : 16;
        for (uint8_t op : {0x45, 0x47}) {
            auto cpu = program({
                0xc5, 0xfe, 0x6f, 0x0f,       // data in ymm1
                0xc5, 0xfe, 0x6f, 0x57, 0x20, // counts in ymm2
                0xc4, 0xe2, vex, op, 0xd2,     // destination aliases counts
                0xc5, 0xfe, 0x7f, 0x57, 0x40,
                // RIP after this instruction is code+28. Counts end at the page boundary.
                0xc4, 0xe2, vex, op, 0x0d, uint8_t(wide ? 0xc4 : 0xd4), 0x1f, 0, 0,
                0xc5, 0xfe, 0x7f, 0x0f, 0xcc,
            });
            if (guarded) enable_native_instruction_guard(*cpu);
            const auto bytes = std::bit_cast<Ymm>(counts);
            cpu->write(data, std::bit_cast<Ymm>(values));
            cpu->write(data + 32, bytes);
            cpu->write(data + page - width, {bytes.data(), width});
            const auto id = cpu->create({.rip = code, .rdi = data});
            const auto step = run(*cpu, id, 5);
            check(step.reason == Reason::budget && step.state.rip == code + 28, "VPSLLVQ/VPSRLVQ RIP length");
            const auto expected = std::bit_cast<Ymm>(Quads{
                op == 0x47 ? values[0] << 4 : values[0] >> 4, 0, 0, wide ? values[3] : 0});
            check(run(*cpu, id).reason == Reason::service && read(*cpu, data) == expected &&
                  read(*cpu, data + 64) == expected, "VPSLLVQ/VPSRLVQ register and memory aliases");
        }
    }
}

void immediate_xmm_shifts(bool guarded) {
    using Quads = std::array<uint64_t, 4>;
    constexpr Words seed{1, 0x80000000, 0x12345678, 0xabcdef01, 4, 5, 6, 7};
    for (uint8_t n : {0, 1, 31, 32, 63, 64, 255}) {
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x07,
            0xc5, 0xf5, 0x76, 0xc9,    // dirty both halves of ymm1
            0xc5, 0xf1, 0x72, 0xf0, n, // vpslld $n, %xmm0, %xmm1
            0xc5, 0xfe, 0x7f, 0x4f, 32,
            0xc5, 0xfe, 0x6f, 0x0f,
            0xc5, 0xf1, 0x72, 0xd1, n, // vpsrld $n, %xmm1, %xmm1
            0xc5, 0xfe, 0x7f, 0x4f, 64,
            0xc5, 0xf5, 0x76, 0xc9,
            0xc5, 0xf1, 0x73, 0xf0, n, // vpsllq $n, %xmm0, %xmm1
            0xc5, 0xfe, 0x7f, 0x4f, 96,
            0xc5, 0xf9, 0x73, 0xd0, n, // vpsrlq $n, %xmm0, %xmm0
            0xc5, 0xfe, 0x7f, 0x07, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data, std::bit_cast<Ymm>(seed));
        Words dl{}, dr{};
        Quads ql{}, qr{};
        const auto q = std::bit_cast<Quads>(seed);
        for (size_t i = 0; i < 4 && n < 32; ++i) {
            dl[i] = seed[i] << n;
            dr[i] = seed[i] >> n;
        }
        for (size_t i = 0; i < 2 && n < 64; ++i) {
            ql[i] = q[i] << n;
            qr[i] = q[i] >> n;
        }
        const auto id = cpu->create({.rip = code, .rdi = data});
        check(run(*cpu, id).reason == Reason::service && read(*cpu, data + 32) == std::bit_cast<Ymm>(dl) &&
              read(*cpu, data + 64) == std::bit_cast<Ymm>(dr) && read(*cpu, data + 96) == std::bit_cast<Ymm>(ql) &&
              read(*cpu, data) == std::bit_cast<Ymm>(qr), "XMM immediate shifts and upper clearing");
    }
}

void immediate_integer_shifts() {
    using Quads = std::array<uint64_t, 4>;
    const Words seed{1, 0x80000000, 0x12345678, 0xabcdef01, 0x80000001, 0, UINT32_MAX, 3};
    for (uint8_t n : {0, 1, 8, 31, 32, 63, 64, 255}) {
        auto reverse = program({
            0xc5, 0xfe, 0x6f, 0x07,
            0xc5, 0xf5, 0x72, 0xd0, n, // vpsrld $n, %ymm0, %ymm1
            0xc5, 0xfd, 0x73, 0xf0, n, // vpsllq $n, %ymm0, %ymm0
            0xc5, 0xfe, 0x7f, 0x07,
            0xc5, 0xfe, 0x7f, 0x4f, 32, 0xcc,
        });
        reverse->write(data, std::bit_cast<Ymm>(seed));
        auto quads = std::bit_cast<Quads>(seed);
        auto words = seed;
        for (auto& q : quads) q = n < 64 ? q << n : 0;
        for (auto& d : words) d = n < 32 ? d >> n : 0;
        auto thread = reverse->create({.rip = code, .rdi = data});
        check(run(*reverse, thread).reason == Reason::service &&
              read(*reverse, data) == std::bit_cast<Ymm>(quads) &&
              read(*reverse, data + 32) == std::bit_cast<Ymm>(words), "VPSLLQ/VPSRLD width or destination");
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x0f,              // vmovdqu (%rdi), %ymm1
            0xc5, 0xad, 0x73, 0xd1, n,           // vpsrlq $n, %ymm1, %ymm10 (vvvv destination)
            0xc5, 0xf5, 0x72, 0xf1, n,           // vpslld $n, %ymm1, %ymm1
            0xc5, 0x7e, 0x7f, 0x57, 0x20,        // vmovdqu %ymm10, 32(%rdi)
            0xc5, 0xfe, 0x7f, 0x4f, 0x40,        // vmovdqu %ymm1, 64(%rdi)
            0xc5, 0x7e, 0x6f, 0x17,              // vmovdqu (%rdi), %ymm10
            0xc4, 0xc1, 0x2d, 0x72, 0xf2, n,     // vpslld $n, %ymm10, %ymm10
            0xc5, 0x7e, 0x7f, 0x57, 0x60,
            0xc5, 0x7e, 0x6f, 0x17,
            0xc4, 0xc1, 0x2d, 0x73, 0xd2, n,     // vpsrlq $n, %ymm10, %ymm10
            0xc5, 0x7e, 0x7f, 0x17, 0xcc,
        });
        cpu->write(data, std::bit_cast<Ymm>(seed));
        auto right = std::bit_cast<Quads>(seed);
        auto left = seed;
        for (auto& q : right) q = n < 64 ? q >> n : 0;
        for (auto& d : left) d = n < 32 ? d << n : 0;
        auto id = cpu->create({.rip = code, .rdi = data});
        check(run(*cpu, id).trap_pc == code + 53 &&
              read(*cpu, data) == std::bit_cast<Ymm>(right) &&
              read(*cpu, data + 96) == std::bit_cast<Ymm>(left) &&
              read(*cpu, data + 32) == std::bit_cast<Ymm>(right) &&
              read(*cpu, data + 64) == std::bit_cast<Ymm>(left), "VPSRLQ/VPSLLD width or destination");
    }
}

void blend_high_byte_mask() {
    auto cpu = program({
        0xc5, 0x7e, 0x6f, 0x57, 0x40,       // vmovdqu 64(%rdi), %ymm10
        0xc5, 0xfe, 0x6f, 0x0f,
        0xc5, 0xfe, 0x6f, 0x57, 0x20,
        0xc4, 0xe3, 0x71, 0x4c, 0xca, 0xa7, // vpblendvb %xmm10, %xmm2, %xmm1, %xmm1
        0xc5, 0xfe, 0x7f, 0x0f, 0xcc,
    });
    const auto lhs = pattern(1), rhs = pattern(101);
    Ymm mask{}, expected{};
    constexpr std::array<uint8_t, 4> signs{1, 127, 128, 255};
    for (size_t i = 0; i < 16; ++i) {
        mask[i] = signs[i % 4];
        expected[i] = i % 4 < 2 ? lhs[i] : rhs[i];
    }
    cpu->write(data, lhs);
    cpu->write(data + 32, rhs);
    cpu->write(data + 64, mask);
    const auto id = cpu->create({.rip = code, .rdi = data});
    check(run(*cpu, id).trap_pc == code + 24 && read(*cpu, data) == expected,
          "VPBLENDVB high mask register and upper clearing");
}

void signed_word_shifts() {
    using Shorts = std::array<int16_t, 16>;
    const Shorts seed{-32768, 32767, -1, 0, 1, -3, 16, -17, 1, 2, 3, 4, 5, 6, 7, 8};
    for (uint8_t n : {0, 1, 14, 15, 16, 255}) {
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x0f,
            0xc5, 0xf1, 0x71, 0xe1, n, // vpsraw $n, %xmm1, %xmm1
            0xc5, 0xfe, 0x7f, 0x0f, 0xcc,
        });
        Shorts expected{};
        for (size_t i = 0; i < 8; ++i) expected[i] = int16_t(seed[i] >> std::min<unsigned>(n, 15));
        cpu->write(data, std::bit_cast<Ymm>(seed));
        const auto id = cpu->create({.rip = code, .rdi = data});
        check(run(*cpu, id).trap_pc == code + 13 && read(*cpu, data) == std::bit_cast<Ymm>(expected),
              "VPSRAW signed saturation, alias and upper clearing");
    }
}

void scalar_integer_transfers() {
    auto cpu = program({
        0xc5, 0xfe, 0x6f, 0x0f,             // vmovdqu (%rdi), %ymm1
        0xc4, 0xe1, 0xf9, 0x7e, 0xc8,       // vmovq %xmm1, %rax
        0xc4, 0xe3, 0xf9, 0x16, 0xc9, 0xff, // vpextrq $255, %xmm1, %rcx
        0xc4, 0xe3, 0x71, 0x22, 0x0a, 0xfe, // vpinsrd $254, (%rdx), %xmm1, %xmm1
        0xc5, 0xfe, 0x7f, 0x4f, 0x20,
        0xc5, 0xf9, 0x6e, 0x0a,             // vmovd (%rdx), %xmm1
        0xc5, 0xfe, 0x7f, 0x4f, 0x40, 0xcc,
    });
    const auto last = data + page - 4;
    cpu->write(data, std::bit_cast<Ymm>(Words{1, 0x81234567, 3, 0xfedcba98, 5, 6, 7, 8}));
    cpu->write(last, std::array<uint8_t, 4>{0xef, 0xbe, 0xad, 0xde});
    auto id = cpu->create({.rip = code, .rdi = data, .rdx = last});
    auto result = run(*cpu, id);
    check(result.trap_pc == code + 35 && result.state.rax == 0x8123456700000001ULL &&
          result.state.rcx == 0xfedcba9800000003ULL, "VMOVQ/VPEXTRQ full-width GPR transfers");
    check(read(*cpu, data + 32) == std::bit_cast<Ymm>(Words{1, 0x81234567, 0xdeadbeef, 0xfedcba98}) &&
          read(*cpu, data + 64) == std::bit_cast<Ymm>(Words{0xdeadbeef}), "VPINSRD/VMOVD m32 and zero upper");
    for (auto offset : {15u, 26u}) {
        result = run(*cpu, cpu->create({.rip = code + offset, .rdi = data, .rdx = last + 1}));
        check(result.reason == Reason::fault && result.detail == "read_unmapped" &&
              result.state.rip == code + offset && result.fault_address == last + 1,
              "VPINSRD/VMOVD short m32");
    }
}

void integer_and_memory() {
    for (bool wide : {false, true}) {
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x0f,
            0xc5, uint8_t(wide ? 0xf5 : 0xf1), 0xdb, 0x0a, // vpand (%rdx), %xmm1/%ymm1, %xmm1/%ymm1
            0xc5, 0xfe, 0x7f, 0x0f, 0xcc,
        });
        const unsigned width = wide ? 32 : 16;
        const auto edge = data + page - width;
        const auto lhs = pattern(9), rhs = pattern(91);
        Ymm expected{};
        for (unsigned i = 0; i < width; ++i) expected[i] = lhs[i] & rhs[i];
        cpu->write(data, lhs);
        cpu->write(edge, std::span(rhs).first(width));
        auto result = run(*cpu, cpu->create({.rip = code, .rdi = data, .rdx = edge + 1}));
        check(result.reason == Reason::fault && result.detail == "read_unmapped" &&
              result.state.rip == code + 4 && result.fault_address == edge + 1 &&
              read(*cpu, data) == lhs, "VPAND short operand");
        result = run(*cpu, cpu->create({.rip = code, .rdi = data, .rdx = edge}));
        check(result.trap_pc == code + 12 && read(*cpu, data) == expected, "VPAND operand width");
    }
}

void avx2_integer_moves() {
    auto shuffle = program({
        0xc5, 0xfe, 0x6f, 0x07,
        0xc4, 0xe2, 0x7d, 0x00, 0x47, 0x20, // vpshufb 32(%rdi), %ymm0, %ymm0
        0xc5, 0xfe, 0x7f, 0x47, 0x40,
        0xc4, 0xe2, 0x7d, 0x33, 0xc0, // vpmovzxwd %xmm0, %ymm0
        0xc5, 0xfe, 0x7f, 0x07, 0xcc,
    });
    auto source = pattern(130);
    Ymm selectors{}, expected_bytes{};
    for (unsigned i = 0; i < 32; ++i) {
        selectors[i] = i % 3 == 0 ? 0x80 : 0x7f - i % 16;
        expected_bytes[i] = i % 3 == 0 ? 0 : source[i < 16 ? 15 - i : 47 - i];
    }
    shuffle->write(data, source);
    shuffle->write(data + 32, selectors);
    auto st = shuffle->create({.rip = code, .rdi = data});
    Words expected_words{};
    for (unsigned i = 0; i < 8; ++i)
        expected_words[i] = expected_bytes[2*i] | (uint32_t(expected_bytes[2*i+1]) << 8);
    check(run(*shuffle, st, 6).reason == Reason::service && read(*shuffle, data + 64) == expected_bytes &&
          read(*shuffle, data) == std::bit_cast<Ymm>(expected_words), "VPSHUFB masking and VPMOVZXWD alias");

    auto cmp = program({
        0xc4, 0xe2, 0x7d, 0x19, 0x02, // vbroadcastsd (%rdx), %ymm0
        0xc4, 0xe2, 0x7d, 0x35, 0x0f, // vpmovzxdq (%rdi), %ymm1
        0xc5, 0xf5, 0x66, 0xd0, // vpcmpgtd %ymm0, %ymm1, %ymm2
        0xc5, 0xed, 0xeb, 0xd1, // vpor %ymm1, %ymm2, %ymm2
        0xc5, 0xfe, 0x7f, 0x17, 0xcc,
    });
    cmp->write(data, std::bit_cast<Ymm>(Words{0,1,2,0x80000000}));
    cmp->write(data + page - 8, std::bit_cast<std::array<uint8_t, 8>>(uint64_t{0xffffffff00000001}));
    auto ct = cmp->create({.rip = code, .rdi = data, .rdx = data + page - 8});
    check(run(*cmp, ct, 6).reason == Reason::service &&
          read(*cmp, data) == std::bit_cast<Ymm>(Words{0,UINT32_MAX,1,UINT32_MAX,UINT32_MAX,UINT32_MAX,0x80000000,UINT32_MAX}),
          "VBROADCASTSD m64, VPMOVZXDQ, signed VPCMPGTD and VPOR");

    auto pairs = program({
        0xc5, 0xfe, 0x6f, 0x07, // vmovdqu (%rdi), %ymm0
        0xc4, 0xe2, 0x7d, 0x59, 0xc0, // vpbroadcastq %xmm0, %ymm0
        0xc5, 0xfe, 0x7f, 0x47, 0x20,
        0xc5, 0xfd, 0x6c, 0x07, // vpunpcklqdq (%rdi), %ymm0, %ymm0
        0xc5, 0xfe, 0x7f, 0x07, 0xcc,
    });
    pairs->write(data, std::bit_cast<Ymm>(Words{1,2,3,4,5,6,7,8}));
    auto pt = pairs->create({.rip = code, .rdi = data});
    check(run(*pairs, pt, 6).reason == Reason::service &&
          read(*pairs, data + 32) == std::bit_cast<Ymm>(Words{1,2,1,2,1,2,1,2}) &&
          read(*pairs, data) == std::bit_cast<Ymm>(Words{1,2,1,2,1,2,5,6}),
          "VPBROADCASTQ aliased source and VPUNPCKLQDQ independent lanes");

    auto route = program({
        0xc5, 0xfe, 0x6f, 0x07, // vmovdqu (%rdi), %ymm0
        0xc4, 0xe3, 0x7d, 0x05, 0xc8, 0x09, // vpermilpd $9, %ymm0, %ymm1
        0xc5, 0xfe, 0x7f, 0x4f, 0x20,
        0xc4, 0xe3, 0x71, 0x21, 0xc8, 0xe1, // vinsertps $225, %xmm0, %xmm1, %xmm1
        0xc5, 0xfe, 0x7f, 0x4f, 0x40,
        0xc4, 0xe3, 0x7d, 0x18, 0xc1, 0x01, // vinsertf128 $1, %xmm1, %ymm0, %ymm0
        0xc5, 0xfe, 0x16, 0xd0, // vmovshdup %ymm0, %ymm2
        0xc5, 0xfc, 0xc6, 0xc2, 0x44, // vshufps $68, %ymm2, %ymm0, %ymm0
        0xc5, 0xfe, 0x7f, 0x07, 0xcc,
    });
    route->write(data, std::bit_cast<Ymm>(Words{1,2,3,4,5,6,7,8}));
    auto rt = route->create({.rip = code, .rdi = data});
    check(run(*route, rt, 10).reason == Reason::service &&
          read(*route, data + 32) == std::bit_cast<Ymm>(Words{3,4,1,2,5,6,7,8}) &&
          read(*route, data + 64) == std::bit_cast<Ymm>(Words{0,4,4,2}) &&
          read(*route, data) == std::bit_cast<Ymm>(Words{1,2,2,2,0,4,4,4}),
          "VPERMILPD, VINSERTPS, VINSERTF128, VMOVSHDUP and VSHUFPS lane routing");

    auto indexed = program({
        0xc4, 0xe3, 0x79, 0x04, 0x5c, 0x4f, 0x10, 0xe0, // vpermilps $224, 16(%rdi,%rcx,2), %xmm3
        0xc4, 0xe3, 0x61, 0x0c, 0x1f, 0x05, // vblendps $5, (%rdi), %xmm3, %xmm3
        0xc5, 0xfe, 0x7f, 0x1f, 0xcc,
    });
    indexed->write(data, std::bit_cast<Ymm>(Words{9, 8, 7, 6}));
    indexed->write(data + page - 32, std::bit_cast<Ymm>(Words{0, 0, 0, 0, 1, 2, 3, 4}));
    auto ix = indexed->create({.rip = code, .rdi = data, .rcx = (page - 32) / 2});
    check(run(*indexed, ix, 4).trap_pc == code + 18 &&
          read(*indexed, data) == std::bit_cast<Ymm>(Words{9, 1, 7, 4}),
          "VPERMILPS indexed m128, VBLENDPS mask and upper lanes");
    auto extract = program({
        0xc5, 0xfe, 0x6f, 0x17,
        0xc4, 0xe3, 0x79, 0x14, 0xd1, 0x1f, // vpextrb $31, %xmm2, %ecx
        0xc4, 0xe3, 0x79, 0x14, 0x54, 0x77, 0x01, 0x0f, // byte store, indexed
        0xcc,
    });
    extract->write(data, std::bit_cast<Ymm>(Words{0, 0, 0, 0xfe000000}));
    auto et = extract->create({.rip = code, .rdi = data, .rsi = 2, .rcx = UINT64_MAX});
    auto ex = run(*extract, et, 4);
    const auto stored = read(*extract, data);
    check(ex.trap_pc == code + 18 && ex.state.rcx == 254 && stored[5] == 254 &&
          stored[4] == 0 && stored[6] == 0, "VPEXTRB indexed byte store and GPR zero extension");
    auto byte_mask = program({
        0xc5, 0xfe, 0x6f, 0x17,
        0xc5, 0xf9, 0xd7, 0xca, // vpmovmskb %xmm2, %ecx
        0xcc,
    });
    byte_mask->write(data, std::bit_cast<Ymm>(Words{0x008000ff, 0, 0, 0x80000000, UINT32_MAX}));
    auto bm = byte_mask->create({.rip = code, .rdi = data, .rcx = UINT64_MAX});
    check(run(*byte_mask, bm, 3).state.rcx == 0x8005, "VPMOVMSKB XMM byte signs and zero extension");

    auto mask = program({
        0xc5, 0xfe, 0x6f, 0x17, // vmovdqu (%rdi), %ymm2
        0xc4, 0xe3, 0x79, 0x04, 0xd2, 0x60, // vpermilps $96, %xmm2, %xmm2
        0xc5, 0xf9, 0x50, 0xca, // vmovmskpd %xmm2, %ecx
        0xc5, 0xfe, 0x7f, 0x17, 0xcc,
    });
    mask->write(data, std::bit_cast<Ymm>(Words{1, UINT32_MAX, 3, 4, 5, 6, 7, 8}));
    auto m = mask->create({.rip = code, .rdi = data, .rcx = UINT64_MAX});
    auto event = run(*mask, m, 5);
    check(event.trap_pc == code + 18 && event.state.rcx == 2 &&
          read(*mask, data) == std::bit_cast<Ymm>(Words{1, 1, 3, UINT32_MAX}),
          "VPERMILPS alias, upper lanes and VMOVMSKPD zero extension");

    auto aligned = program({
        0xc5, 0xfd, 0x6f, 0x0d, 0xf8, 0x0f, 0, 0, // vmovdqa 4088(%rip), %ymm1
        0xc5, 0xfe, 0x7f, 0x0f,                   // vmovdqu %ymm1, (%rdi)
        0xcc,
    });
    const auto bits = pattern(131);
    aligned->write(data, bits);
    const auto thread = aligned->create({.rip = code, .rdi = data + 65});
    check(run(*aligned, thread, 3).trap_pc == code + 12 && read(*aligned, data + 65) == bits,
          "VMOVDQA aligned RIP-relative YMM load");


    auto permute = program({
        0xc4, 0xe3, 0xfd, 0x01, 0x04, 0x4f, 0x4e, // vpermpd $78, (%rdi,%rcx,2), %ymm0
        0xc5, 0xfe, 0x7f, 0x07, 0xcc,
    });
    const auto input = data + page - 32;
    permute->write(input, bits);
    auto rotated = bits;
    std::rotate(rotated.begin(), rotated.begin() + 16, rotated.end());
    const auto p = permute->create({.rip = code, .rdi = data, .rcx = (page - 32) / 2});
    check(run(*permute, p, 3).trap_pc == code + 11 && read(*permute, data) == rotated,
          "VPERMPD memory bit permutation");
    const auto short_load = permute->create({.rip = code, .rdi = input + 1});
    check(run(*permute, short_load).fault_address == input + 1, "short VPERMPD operand");

    auto lane = program({
        0xc4, 0xe2, 0x7d, 0x1a, 0x05, 0xe7, 0x1f, 0, 0, // vbroadcastf128 m128, %ymm0
        0xc5, 0xfe, 0x7f, 0x07, 0xcc,
    });
    lane->write(data + page - 16, std::span(bits).first(16));
    const auto lane_thread = lane->create({.rip = code, .rdi = data});
    auto doubled = bits;
    std::copy_n(bits.begin(), 16, doubled.begin() + 16);
    check(run(*lane, lane_thread, 3).trap_pc == code + 13 && read(*lane, data) == doubled,
          "VBROADCASTF128 bounded m128 copies both lanes");
    auto short_lane = program({0xc4, 0xe2, 0x7d, 0x1a, 0x07});
    auto missing = short_lane->create({.rip = code, .rdi = data + page - 15});
    check(run(*short_lane, missing).fault_address == data + page - 15, "short VBROADCASTF128");

    auto ss = program({
        0xc4, 0xe2, 0x7d, 0x18, 0x05, 0xf3, 0x1f, 0, 0, // vbroadcastss 8179(%rip), %ymm0
        0xc5, 0xfe, 0x7f, 0x07, 0xcc,
    });
    const auto scalar = std::bit_cast<std::array<uint8_t, 4>>(uint32_t{0xffc00001});
    ss->write(data + page - 4, scalar);
    const auto ss_thread = ss->create({.rip = code, .rdi = data});
    Words repeated;
    repeated.fill(0xffc00001);
    check(run(*ss, ss_thread, 3).trap_pc == code + 13 && read(*ss, data) == std::bit_cast<Ymm>(repeated),
          "VBROADCASTSS bounded m32 load preserves NaN payload");

    // Each source ends exactly at the last readable byte.
    auto cpu = program({
        0xc4, 0xe2, 0x7d, 0x58, 0x05, 0xf3, 0x1f, 0, 0, // vpbroadcastd 8179(%rip), %ymm0
        0xc5, 0xfe, 0x7f, 0x07,                         // vmovdqu %ymm0, (%rdi)
        0xc4, 0xe2, 0x7d, 0x21, 0x4c, 0x8a, 0xf8,       // vpmovsxbd -8(%rdx,%rcx,4), %ymm1
        0xc5, 0xfe, 0x7f, 0x4f, 0x20,                   // vmovdqu %ymm1, 32(%rdi)
        0xcc,
    });
    constexpr auto end = data + page;
    const std::array<uint8_t, 8> bytes{0x80, 0xff, 0, 127, 1, 0xfe, 0x81, 42};
    cpu->write(end - 8, bytes);
    const auto id = cpu->create({.rip = code, .rdi = data, .rdx = end - 12, .rcx = 3});
    const auto result = run(*cpu, id, 5);
    check(result.reason == Reason::service && result.trap_pc == code + 25, "AVX2 memory instruction lengths");
    Words broadcast;
    broadcast.fill(0x2a81fe01);
    check(read(*cpu, data) == std::bit_cast<Ymm>(broadcast), "VPBROADCASTD RIP m32 to YMM");
    const Words extended{0xffffff80, UINT32_MAX, 0, 127, 1, 0xfffffffe, 0xffffff81, 42};
    check(read(*cpu, data + 32) == std::bit_cast<Ymm>(extended), "VPMOVSXBD SIB m64 to YMM");
    const auto bad = cpu->create({.rip = code + 13, .rdx = end - 11, .rcx = 3});
    const auto fault = run(*cpu, bad);
    check(fault.reason == Reason::fault && fault.detail == "read_unmapped" &&
          fault.fault_address == end - 7 && fault.state.rip == code + 13, "VPMOVSXBD short operand");
}

void blend_variable_pd() {
    using Lanes = std::array<uint64_t, 4>;
    const Lanes left{0x7ff8000000001234, 0x8000000000000000, 3, 4};
    const Lanes right{0x0123456789abcdef, 0xfff8000000005678, 5, 6};
    auto trial = [&](uint8_t mask_register, Lanes mask, Lanes expected) {
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x07,              // ymm0 = initial destination
            0xc5, 0xfe, 0x6f, 0x4f, 0x20,        // ymm1 = right
            0xc5, 0xfe, 0x6f, 0x57, 0x40,        // ymm2 = left
            0xc5, 0xfe, 0x6f, 0x5f, 0x60,        // ymm3 = separate mask
            0xc4, 0xe3, 0x69, 0x4b, 0xc1, mask_register,
            0xc5, 0xfe, 0x7f, 0x07, 0xcc,
        });
        cpu->write(data, mask_register ? pattern(23) : std::bit_cast<Ymm>(mask));
        cpu->write(data + 32, std::bit_cast<Ymm>(right));
        cpu->write(data + 64, std::bit_cast<Ymm>(left));
        cpu->write(data + 96, mask_register ? std::bit_cast<Ymm>(mask) : pattern(17));
        auto id = cpu->create({.rip = code, .rdi = data});
        check(run(*cpu, id).reason == Reason::service && read(*cpu, data) == std::bit_cast<Ymm>(expected),
              "VBLENDVPD qword signs, mask alias and upper clearing");
    };
    // Only bit 63 of each mask qword selects the right operand.
    trial(0x00, {0x8000000000000000, 0x7fffffffffffffff, 1, 2}, {right[0], left[1]});
    trial(0x00, {0x0000000080000000, UINT64_MAX, 1, 2}, {left[0], right[1]});
    trial(0x30, {0x7fffffffffffffff, 0x8000000000000000, 1, 2}, {left[0], right[1]});
    for (bool guarded : {false, true}) {
        // Signed RIP-relative displacement includes the trailing mask byte.
        const auto disp = std::bit_cast<std::array<uint8_t,4>>(uint32_t(data + 32 - (code + 19)));
        auto cpu = program({
            0xc5,0xfe,0x6f,0x07, 0xc5,0xfe,0x6f,0x57,64,
            0xc4,0xe3,0x69,0x4b,0x05,disp[0],disp[1],disp[2],disp[3],0x00,
            0xc5,0xfe,0x7f,0x07,0xcc});
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data, std::bit_cast<Ymm>(Lanes{0,UINT64_MAX,5,6}));
        cpu->write(data + 32, std::bit_cast<Ymm>(right));
        cpu->write(data + 64, std::bit_cast<Ymm>(left));
        auto id = cpu->create({.rip = code, .rdi = data});
        check(run(*cpu, id).reason == Reason::service &&
              read(*cpu, data) == std::bit_cast<Ymm>(Lanes{left[0],right[1]}),
              "VBLENDVPD RIP-relative m128 and aliased mask");
    }
    for (bool guarded : {false, true}) {
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x17,       // ymm2 = left
            0xc5, 0xfe, 0x6f, 0x0e,       // ymm1 = right
            0xc5, 0x7e, 0x6f, 0x57, 32,   // ymm10 = mask
            0xc4, 0xe3, 0x6d, 0x4b, 0xc1, 0xa7, // vblendvpd %ymm10,%ymm1,%ymm2,%ymm0
            0xc4, 0x63, 0x6d, 0x4b, 0x16, 0xa3, // vblendvpd %ymm10,(%rsi),%ymm2,%ymm10
            0xc5, 0xfe, 0x7f, 0x07,
            0xc5, 0x7e, 0x7f, 0x57, 32, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        const Lanes mask{0x80000000, UINT64_MAX, 0x8000000000000000, 0x7fffffffffffffff};
        const auto expected = std::bit_cast<Ymm>(Lanes{left[0], right[1], right[2], left[3]});
        cpu->write(data, std::bit_cast<Ymm>(left));
        cpu->write(data + 32, std::bit_cast<Ymm>(mask));
        cpu->write(data + page - 32, std::bit_cast<Ymm>(right));
        const auto id = cpu->create({.rip = code, .rdi = data, .rsi = data + page - 32});
        const auto result = run(*cpu, id);
        check(result.reason == Reason::service && result.trap_pc == code + 34 &&
              read(*cpu, data) == expected && read(*cpu, data + 32) == expected,
              "VBLENDVPD YMM high mask register, m256 and NaN payloads");
    }
}

void duplicate_registers(bool guarded) {
    constexpr Words input{0x7f800001, 1, 0x80000000, 3, 4, 5, 6, 7};
    constexpr Words dup{input[0], input[0], input[2], input[2]};
    constexpr Words broadcast{input[0], 1, input[0], 1, input[0], 1, input[0], 1};
    auto cpu = program({
        0xc5, 0x7e, 0x6f, 0x0f,          // vmovdqu ymm9, [rdi]
        0xc4, 0xc2, 0x7d, 0x19, 0xc1,    // vbroadcastsd ymm0, xmm9
        0xc5, 0xfe, 0x7f, 0x47, 32,
        0xc4, 0x41, 0x7a, 0x12, 0xc9,    // vmovsldup xmm9, xmm9
        0xc5, 0x7e, 0x7f, 0x4f, 64,
        0xc5, 0x7e, 0x6f, 0x0f,
        0xc4, 0x42, 0x7d, 0x19, 0xc9,    // vbroadcastsd ymm9, xmm9
        0xc5, 0x7e, 0x7f, 0x4f, 96,
        0xc5, 0xfe, 0x6f, 0x07,
        0xc5, 0xfa, 0x12, 0xc0,          // vmovsldup xmm0, xmm0
        0xc5, 0xfe, 0x7f, 0x07, 0xcc});
    if (guarded) enable_native_instruction_guard(*cpu);
    cpu->write(data, std::bit_cast<Ymm>(input));
    const auto id = cpu->create({.rip=code, .rdi=data});
    check(run(*cpu, id).reason == Reason::service, "register duplicate decode");
    check(read(*cpu, data) == std::bit_cast<Ymm>(dup) &&
          read(*cpu, data + 64) == std::bit_cast<Ymm>(dup), "VMOVSLDUP alias and YMMH clearing");
    check(read(*cpu, data + 32) == std::bit_cast<Ymm>(broadcast) &&
          read(*cpu, data + 96) == std::bit_cast<Ymm>(broadcast), "VBROADCASTSD high register and alias");
}

void permute_dwords(bool guarded) {
    constexpr Words input{0x7f800001, 1, 2, 3, 4, 5, 6, 0x80000000};
    constexpr Words indices{0xffffffff, 12, 5, 0, 1, 0x80000000, 3, 6};
    constexpr Words expected{0x80000000, 4, 5, 0x7f800001, 1, 0x7f800001, 3, 6};
    for (uint8_t opcode : {0x16, 0x36}) {
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x1f,              // ymm3 = input
            0xc5, 0x7e, 0x6f, 0x4f, 32,          // ymm9 = indices
            0xc4, 0xe2, 0x35, opcode, 0xdb,      // ymm3 = permute(ymm9, ymm3)
            0xc5, 0xfe, 0x7f, 0x5f, 64,
            0xc4, 0x62, 0x35, opcode, 0x0c, 0x0f,// ymm9 = permute(ymm9, [rdi+rcx])
            0xc5, 0x7e, 0x7f, 0x4f, 96, 0xcc});
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data, std::bit_cast<Ymm>(input));
        cpu->write(data + 32, std::bit_cast<Ymm>(indices));
        cpu->write(data + page - 32, std::bit_cast<Ymm>(input));
        const auto id = cpu->create({.rip=code, .rdi=data, .rcx=page - 32});
        const auto result = run(*cpu, id);
        check(result.reason == Reason::service && result.trap_pc == code + 30 &&
              read(*cpu, data + 64) == std::bit_cast<Ymm>(expected) &&
              read(*cpu, data + 96) == std::bit_cast<Ymm>(expected),
              "VPERMPS/VPERMD aliased cross-lane selection");
        const auto partial = cpu->create({.rip=code, .rdi=data, .rcx=page - 31});
        const auto fault = run(*cpu, partial);
        check(fault.reason == Reason::fault && fault.state.rip == code + 19 &&
              fault.detail == "read_unmapped" && fault.fault_address == data + page - 31,
              "VPERMPS/VPERMD short indexed operand");
    }
}

void bytes_to_dwords(bool guarded) {
    for (bool wide : {false, true}) {
        const uint8_t control = wide ? 0x7d : 0x79;
        const size_t count = wide ? 8 : 4;
        auto cpu = program({
            0xc4,0x62,control,0x31,0x0c,0x0f, // vpmovzxbd xmm9/ymm9, [rdi+rcx]
            0xc5,0x7e,0x7f,0x0f,
            0xc5,0xfe,0x6f,0x47,64,           // seed all lanes including YMMH
            0xc4,0xe2,control,0x31,0xc0,      // vpmovzxbd xmm0/ymm0, xmm0
            0xc5,0xfe,0x7f,0x47,32, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        auto input = pattern(221);
        input[0] = 0;
        input[1] = 128;
        input[7] = 255;
        cpu->write(data + 64, input);
        cpu->write(data + page - count, std::span(input).first(count));
        const auto id = cpu->create({.rip=code, .rdi=data, .rcx=page-count});
        Words expected{};
        for (size_t i = 0; i < count; ++i) expected[i] = input[i];
        check(run(*cpu, id).reason == Reason::service &&
              read(*cpu, data) == std::bit_cast<Ymm>(expected) &&
              read(*cpu, data+32) == std::bit_cast<Ymm>(expected),
              "VPMOVZXBD indexed high register, alias and upper lanes");
        const auto partial = cpu->create({.rip=code, .rdi=data, .rcx=page-count+1});
        const auto fault = run(*cpu, partial);
        check(fault.reason == Reason::fault && fault.state.rip == code &&
              fault.detail == "read_unmapped" && fault.fault_address == data + page - count + 1,
              "VPMOVZXBD short indexed operand");
    }
}

template<class Source, class Dest>
void widen_signed(bool guarded, uint8_t opcode) {
    std::array<Source, 32 / sizeof(Source)> input{
        std::numeric_limits<Source>::min(), std::numeric_limits<Source>::max(), -1, 0, -9, 42, -77, 1};
    std::fill(input.begin()+8, input.end(), -23);
    const auto bytes = std::bit_cast<Ymm>(input);
    for (bool wide : {false, true}) {
        const uint8_t vex = wide ? 0x7d : 0x79;
        const size_t lanes = (wide ? 32 : 16) / sizeof(Dest);
        const size_t width = lanes * sizeof(Source);
        const auto edge = data + page - width;
        auto cpu = program({
            0xc4,0xe2,vex,opcode,0x87,0,1,0,0,       // vpmovsx* dst0, [rdi+256]
            0xc5,0xfe,0x7f,0x06,                     // store ymm0
            0xc5,0xfe,0x6f,0x46,64,                  // seed upper lanes too
            0xc4,0xe2,uint8_t(vex|0x80),opcode,0xc0, // vpmovsx* dst0, xmm0 (W=1)
            0xc5,0xfe,0x7f,0x46,32, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data+64, bytes);
        cpu->write(edge, std::span(bytes).first(width));
        std::array<Dest, 32 / sizeof(Dest)> expected{};
        std::copy_n(input.begin(), lanes, expected.begin());
        const auto id = cpu->create({.rip=code, .rdi=edge-256, .rsi=data});
        check(run(*cpu,id).reason == Reason::service &&
              read(*cpu,data) == std::bit_cast<Ymm>(expected) &&
              read(*cpu,data+32) == std::bit_cast<Ymm>(expected),
              "VPMOVSX signed lanes, memory width, alias and upper clear");
        const auto partial = cpu->create({.rip=code, .rdi=edge-255, .rsi=data});
        const auto fault = run(*cpu,partial);
        check(fault.reason == Reason::fault && fault.state.rip == code &&
              fault.detail == "read_unmapped" && fault.fault_address == edge+1,
              "VPMOVSX short memory operand");
    }
}

void widen_unsigned_bytes(bool guarded) {
    auto cpu = program({
        0x48, 0x89, 0xfb,                      // mov rbx, rdi
        0xc4, 0xe2, 0x7d, 0x30, 0x04, 0x0b,    // vpmovzxbw ymm0, [rbx+rcx]
        0xc5, 0xfe, 0x7f, 0x07,
        0xc5, 0xfe, 0x6f, 0x4f, 64,            // seed all 32 bytes
        0xc4, 0xe2, 0x7d, 0x30, 0xc9,          // vpmovzxbw ymm1, xmm1
        0xc5, 0xfe, 0x7f, 0x4f, 32, 0xcc,
    });
    if (guarded) enable_native_instruction_guard(*cpu);
    auto input = pattern(219);
    input[0] = 0x80;
    input[15] = 0xff;
    cpu->write(data + 64, input);
    cpu->write(data + page - 16, std::span(input).first(16));
    const auto id = cpu->create({.rip=code, .rdi=data, .rcx=page - 16});
    const auto result = run(*cpu, id);
    Ymm expected{};
    for (unsigned i = 0; i < 16; ++i) expected[2 * i] = input[i];
    check(result.reason == Reason::service && result.trap_pc == code + 28 &&
          read(*cpu, data) == expected && read(*cpu, data + 32) == expected,
          "VPMOVZXBW indexed m128 and aliased XMM source");
    const auto partial = cpu->create({.rip=code, .rdi=data, .rcx=page - 15});
    const auto fault = run(*cpu, partial);
    check(fault.reason == Reason::fault && fault.state.rip == code + 3 &&
          fault.detail == "read_unmapped" && fault.fault_address == data + page - 15,
          "VPMOVZXBW short operand");
}

void rectangle_mask(bool guarded) {
    auto cpu = program({
        0xc5,0xf8,0x28,0x07,           // vmovaps xmm0, [rdi]
        0xc5,0xf9,0x70,0xd0,0xe7,      // vpshufd xmm2, xmm0, 231
        0xc5,0xf9,0x70,0xe0,0xc5,      // vpshufd xmm4, xmm0, 197
        0xc5,0xf1,0xef,0xc9,           // vpxor xmm1, xmm1, xmm1
        0xc4,0xe3,0x69,0x02,0xd9,0x0a, // vpblendd xmm3, xmm2, xmm1, 10
        0xc4,0xe3,0x59,0x02,0xc9,0x0a, // vpblendd xmm1, xmm4, xmm1, 10
        0xc4,0xe2,0x61,0x29,0xc9,      // vpcmpeqq xmm1, xmm3, xmm1
        0xc5,0xf9,0x50,0xd1,           // vmovmskpd edx, xmm1
        0xcc,
    });
    if (guarded) enable_native_instruction_guard(*cpu);
    for (unsigned mask : {0u,3u,1u,2u}) {
        // The blend zero-extends the height and width into separate qwords.
        cpu->write(data,std::bit_cast<Ymm>(Words{0,0,mask & 2 ? 0u : 3840u,mask & 1 ? 0u : 2160u}));
        const auto id = cpu->create({.rip=code,.rdi=data,.rdx=UINT64_MAX});
        const auto result = run(*cpu,id);
        check(result.reason == Reason::service && result.state.rdx == mask,
              "VPCMPEQQ rectangle mask");
    }
}

void blend_dwords(bool guarded) {
    constexpr Words a{0x7f800001, 2, 3, 0x80000000, 5, 6, 7, 8};
    constexpr Words b{9, 0xffc00001, 11, 12, 13, 14, 15, 16};
    for (bool wide : {false, true}) {
        const uint8_t vex = wide ? 0x7d : 0x79;
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x07,                // vmovdqu ymm0, [rdi]
            0xc5, 0xfe, 0x6f, 0x4f, 32,            // vmovdqu ymm1, [rdi+32]
            0xc5, 0xfe, 0x6f, 0x17,                // seed ymm2, including upper half
            0xc4, 0xe3, vex, 0x02, 0xd1, 0x07,     // vpblendd v2, v0, v1, 7
            0xc5, 0xfe, 0x7f, 0x57, 64,
            0xc4, 0xe3, vex, 0x02, 0x06, 0xb6,     // vpblendd v0, v0, [rsi], 0xb6
            0xc5, 0xfe, 0x7f, 0x47, 96, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data, std::bit_cast<Ymm>(a));
        cpu->write(data + 32, std::bit_cast<Ymm>(b));
        const size_t width = wide ? 32 : 16;
        const auto edge = data + page - width;
        const auto bytes = std::bit_cast<Ymm>(b);
        cpu->write(edge, std::span(bytes).first(width));
        const auto id = cpu->create({.rip=code, .rdi=data, .rsi=edge});
        const auto result = run(*cpu, id);
        const Words reg{9, b[1], 11, a[3], wide ? 5u : 0, wide ? 6u : 0, wide ? 7u : 0, wide ? 8u : 0};
        const Words mem{a[0], b[1], 11, a[3], wide ? 13u : 0, wide ? 14u : 0, wide ? 7u : 0, wide ? 16u : 0};
        check(result.reason == Reason::service && result.trap_pc == code + 35 &&
              read(*cpu, data + 64) == std::bit_cast<Ymm>(reg) &&
              read(*cpu, data + 96) == std::bit_cast<Ymm>(mem), "VPBLENDD register and memory lanes");
        const auto partial = cpu->create({.rip=code, .rdi=data, .rsi=edge + 1});
        const auto fault = run(*cpu, partial);
        check(fault.reason == Reason::fault && fault.state.rip == code + 24 &&
              fault.detail == "read_unmapped" && fault.fault_address == edge + 1,
              "VPBLENDD short operand");
        // The immediate follows the SIB and signed displacement. Use an
        // unaligned source with the same lanes as the base-only case.
        auto indexed = program({
            0xc5, 0xfe, 0x6f, 0x07,
            0xc4, 0xe3, vex, 0x02, 0x44, 0x8a, 0xf8, 0xb6, // v0, v0, [rdx+rcx*4-8]
            0xc5, 0xfe, 0x7f, 0x47, 64, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*indexed);
        indexed->write(data, std::bit_cast<Ymm>(a));
        indexed->write(data + 105, bytes);
        const auto sib = run(*indexed, indexed->create({.rip=code, .rdi=data, .rdx=data + 101, .rcx=3}));
        check(sib.reason == Reason::service && sib.trap_pc == code + 17 &&
              read(*indexed, data + 64) == std::bit_cast<Ymm>(mem), "VPBLENDD indexed memory lanes");
    }
}

void extract_float_half(bool guarded) {
    constexpr auto edge = data + page;
    const auto seed = std::bit_cast<Ymm>(Words{1, 2, 3, 4, 0x7f800123, 6, 7, 0x80000000});
    const auto guard = pattern(33);
    for (uint8_t imm : {0xfe, 0xff}) {
        auto cpu = program({
            0xc5, 0x7e, 0x6f, 0x0f,              // vmovdqu (%rdi), %ymm9
            0xc4, 0x63, 0x7d, 0x19, 0x0a, imm,   // vextractf128 $imm, %ymm9, (%rdx)
            0xc4, 0x43, 0x7d, 0x19, 0xc9, imm,   // vextractf128 $imm, %ymm9, %xmm9
            0xc5, 0x7e, 0x7f, 0x4f, 0x20,        // vmovdqu %ymm9, 32(%rdi)
            0xc5, 0x7e, 0x6f, 0x0f,
            0xc4, 0x43, 0x79, 0x04, 0xc9, 0x72,  // vpermilps $114, %xmm9, %xmm9
            0xc5, 0x7e, 0x7f, 0x4f, 0x40, 0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data, seed);
        cpu->write(edge - 32, guard);
        Ymm half{};
        std::copy_n(seed.begin() + 16 * (imm & 1), 16, half.begin());
        auto stored = guard;
        std::copy_n(half.begin(), 16, stored.begin() + 16);
        const auto id = cpu->create({.rip = code, .rdi = data, .rdx = edge - 16});
        const auto result = run(*cpu, id);
        check(result.reason == Reason::service && result.trap_pc == code + 36 &&
              read(*cpu, edge - 32) == stored && read(*cpu, data + 32) == half,
              "VEXTRACTF128 lane selection, aliased destination and memory width");
        check(read(*cpu, data + 64) == std::bit_cast<Ymm>(Words{3, 1, 4, 2}),
              "VPERMILPS high XMM immediate and upper clearing");
        cpu->write(edge - 32, guard);
        const auto fault = run(*cpu, cpu->create({.rip = code, .rdi = data, .rdx = edge - 15}));
        check(fault.reason == Reason::fault && fault.detail == "write_unmapped" &&
              fault.state.rip == code + 4 && fault.fault_address == edge - 15 &&
              read(*cpu, edge - 32) == guard, "VEXTRACTF128 partial store");
    }
    auto reserved = program({0xc4, 0xe3, 0x75, 0x19, 0xc1, 1, 0xcc});
    if (guarded) enable_native_instruction_guard(*reserved);
    const auto invalid = run(*reserved, reserved->create({.rip = code}));
    check(invalid.reason == Reason::fault && invalid.detail == "invalid_instruction" &&
          invalid.state.rip == code, "VEXTRACTF128 reserved vvvv");
}

void avx2_integer_registers() {
    // Binary operations overwrite their second source (ymm1). Verify the
    // other input too, especially for VPSLLW where vvvv encodes the result.
    auto trial = [](std::initializer_list<uint8_t> instruction, Ymm a, Ymm b, Ymm expected, const char* name) {
        auto cpu = program({
            0xc5, 0xfe, 0x6f, 0x07,       // vmovdqu (%rdi), %ymm0
            0xc5, 0xfe, 0x6f, 0x4f, 0x20, // vmovdqu 32(%rdi), %ymm1
        });
        cpu->write(code + 9, {instruction.begin(), instruction.size()});
        cpu->write(code + 9 + instruction.size(), std::array<uint8_t, 11>{
            0xc5, 0xfe, 0x7f, 0x47, 0x40, // vmovdqu %ymm0, 64(%rdi)
            0xc5, 0xfe, 0x7f, 0x4f, 0x60, // vmovdqu %ymm1, 96(%rdi)
            0xcc,
        });
        cpu->write(data, a);
        cpu->write(data + 32, b);
        const auto id = cpu->create({.rip = code, .rdi = data});
        const auto result = run(*cpu, id, 6);
        check(result.reason == Reason::service && read(*cpu, data + 64) == a &&
              read(*cpu, data + 96) == expected, name);
    };
    const auto a = std::bit_cast<Ymm>(Words{UINT32_MAX, 0x80000001, 32, 11, 1, 0xfffffffe, 3, 0x400080ff});
    const auto b = std::bit_cast<Ymm>(Words{2, 31, 32, 33, 5, 6, 7, 8});
    trial({0xc5, 0xfd, 0xfe, 0xc9}, a, b,
          std::bit_cast<Ymm>(Words{1, 0x80000020, 64, 44, 6, 4, 10, 0x40008107}), "VPADDD YMM wrap");
    trial({0xc4, 0xe2, 0x7d, 0x3b, 0xc9}, a, b,
          std::bit_cast<Ymm>(Words{2, 31, 32, 11, 1, 6, 3, 8}), "VPMINUD YMM unsigned");
    trial({0xc5, 0xfd, 0xdb, 0xc9}, a, b,
          std::bit_cast<Ymm>(Words{2, 1, 32, 1, 1, 6, 3, 8}), "VPAND YMM");
    trial({0xc5, 0xfd, 0xfc, 0xc9}, a, b,
          std::bit_cast<Ymm>(Words{0xffffff01, 0x80000020, 64, 44, 6, 0xffffff04, 10, 0x40008007}),
          "VPADDB YMM byte wrap");
    trial({0xc4, 0xe3, 0xfd, 0x00, 0xc9, 0x1b}, a, b,
          std::bit_cast<Ymm>(Words{7, 8, 5, 6, 32, 33, 2, 31}), "VPERMQ in-place reverse");
    trial({0xc4, 0xe2, 0x7d, 0x21, 0xc9}, b, a,
          std::bit_cast<Ymm>(Words{UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 1, 0, 0, 0xffffff80}),
          "VPMOVSXBD aliased XMM source");
    trial({0xc5, 0xf5, 0x71, 0xf0, 1}, a, b,
          std::bit_cast<Ymm>(Words{0xfffefffe, 2, 64, 22, 2, 0xfffefffc, 6, 0x800001fe}),
          "VPSLLW YMM vvvv destination");
    trial({0xc5, 0xf5, 0x71, 0xf1, 16}, a, b, {}, "VPSLLW count at word width");

    using Shorts = std::array<int16_t, 16>;
    trial({0xc4, 0xe2, 0x7d, 0x20, 0xc9}, a, Ymm{128, 255, 1, 127},
          std::bit_cast<Ymm>(Shorts{-128, -1, 1, 127}), "VPMOVSXBW sign extension");
    trial({0xc5, 0xf9, 0x64, 0xc9}, Ymm{127, 0, 255, 128}, Ymm{128, 255, 255, 127},
          Ymm{255, 255}, "VPCMPGTB signed bytes");
    trial({0xc5, 0xf1, 0x71, 0xf1, 7}, a, Ymm{1, 1}, Ymm{128, 128}, "VPSLLW XMM");
    const auto wa = std::bit_cast<Ymm>(Shorts{-1, 0, 8, -32768, 0, 0, 0, 0, 1});
    const auto wb = std::bit_cast<Ymm>(Shorts{2, 1, 8, 32767, 0, 0, 0, 0, 2});
    trial({0xc4, 0xe2, 0x7d, 0x3e, 0xc9}, wa, wb,
          std::bit_cast<Ymm>(Shorts{-1, 1, 8, -32768, 0, 0, 0, 0, 2}), "VPMAXUW unsigned words");
    trial({0xc5, 0xfd, 0x75, 0xc9}, wa, wb,
          std::bit_cast<Ymm>(Shorts{0, 0, -1, 0, -1, -1, -1, -1, 0, -1, -1, -1, -1, -1, -1, -1}),
          "VPCMPEQW full lane masks");
    const auto signed_a = std::bit_cast<Ymm>(Shorts{-1, 0, 1, 127, 128, 254, 255, 256,
                                                    11, 12, 13, 14, -32768, 32767, 300, 200});
    const auto signed_b = std::bit_cast<Ymm>(Shorts{21, 22, 23, 24, 25, 26, 27, 28,
                                                    -3, 42, 255, 256, 231, 232, 233, 234});
    trial({0xc5, 0xf9, 0x63, 0xc9}, signed_a, signed_b,
          Ymm{255, 0, 1, 127, 127, 127, 127, 127, 21, 22, 23, 24, 25, 26, 27, 28}, "VPACKSSWB XMM");
    Ymm packed{0, 0, 1, 127, 128, 254, 255, 255, 21, 22, 23, 24, 25, 26, 27, 28,
               11, 12, 13, 14, 0, 255, 255, 200, 0, 42, 255, 255, 231, 232, 233, 234};
    trial({0xc5, 0xfd, 0x67, 0xc9}, signed_a, signed_b, packed, "VPACKUSWB lane-local saturation");
    std::fill(packed.begin() + 16, packed.end(), 0);
    trial({0xc5, 0xf9, 0x67, 0xc9}, signed_a, signed_b, packed, "VPACKUSWB XMM upper clearing");

    const auto da = std::bit_cast<Ymm>(Words{0x80000000, 65535, 65536, 42, 9, 10, 11, 12});
    const auto db = std::bit_cast<Ymm>(Words{1, UINT32_MAX, 32768, 65534, 0x7fffffff, 0, 13, 14});
    const auto saturated = std::bit_cast<Ymm>(Shorts{0, -1, -1, 42, 1, 0, -32768, -2,
                                                    9, 10, 11, 12, -1, 0, 13, 14});
    trial({0xc4, 0xe2, 0x7d, 0x2b, 0xc9}, da, db, saturated, "VPACKUSDW YMM lane saturation");
    trial({0xc4, 0xe2, 0x79, 0x2b, 0xc9}, da, db,
          std::bit_cast<Ymm>(Shorts{0, -1, -1, 42, 1, 0, -32768, -2}), "VPACKUSDW XMM clearing");
    trial({0xc5, 0xfd, 0xfd, 0xc9}, wa, wb, std::bit_cast<Ymm>(Shorts{1, 1, 16, -1, 0, 0, 0, 0, 3}),
          "VPADDW YMM wrap without carry");
    trial({0xc5, 0xf9, 0xfd, 0xc9}, wa, wb, std::bit_cast<Ymm>(Shorts{1, 1, 16, -1}),
          "VPADDW XMM clearing");
    trial({0xc5, 0xf5, 0x71, 0xd1, 15}, a, saturated,
          std::bit_cast<Ymm>(Shorts{0, 1, 1, 0, 0, 0, 1, 1, 0, 0, 0, 0, 1}), "VPSRLW YMM alias");
    trial({0xc5, 0xf1, 0x71, 0xd0, 1}, wa, wb,
          std::bit_cast<Ymm>(Shorts{32767, 0, 4, 16384}), "VPSRLW XMM vvvv destination");
    trial({0xc5, 0xf5, 0x71, 0xd1, 16}, a, saturated, {}, "VPSRLW count at word width");

    trial({0xc4, 0xe3, 0x7d, 0x39, 0xc9, 1}, a, b,
          std::bit_cast<Ymm>(Words{5, 6, 7, 8}), "VEXTRACTI128 high half into aliased XMM");
    trial({0xc4, 0xe3, 0x7d, 0x39, 0xc1, 0}, a, b,
          std::bit_cast<Ymm>(Words{UINT32_MAX, 0x80000001, 32, 11}), "VEXTRACTI128 low half into XMM");

    trial({0xc5, 0xfd, 0x6b, 0xc9},
          std::bit_cast<Ymm>(std::array<int32_t, 8>{-32769, -32768, 32767, 32768, 9, -10, INT32_MIN, INT32_MAX}),
          std::bit_cast<Ymm>(std::array<int32_t, 8>{1, 2, 3, 4, 50000, -50000, 7, -8}),
          std::bit_cast<Ymm>(Shorts{-32768, -32768, 32767, 32767, 1, 2, 3, 4,
                                     9, -10, -32768, 32767, 32767, -32768, 7, -8}), "VPACKSSDW lane order");
    trial({0xc5, 0xfd, 0x63, 0xc9},
          std::bit_cast<Ymm>(Shorts{-129, -128, 127, 128, 0, 1, -2, 3, 9, 10, 11, 12, 13, 14, 15, 16}),
          std::bit_cast<Ymm>(Shorts{21, 22, 23, 24, 25, 26, 27, 28, -32768, 32767, -1, 0, 4, 5, 6, 7}),
          Ymm{128, 128, 127, 127, 0, 1, 254, 3, 21, 22, 23, 24, 25, 26, 27, 28,
              9, 10, 11, 12, 13, 14, 15, 16, 128, 127, 255, 0, 4, 5, 6, 7}, "VPACKSSWB lane order");
}

void avx2_utf16_ascii_lowercase() {
    // For each widened code unit, unsigned (c - 'A') <= 25 selects a +32 adjustment.
    auto cpu = program({
        0xc5, 0xfa, 0x6f, 0x07,           // vmovdqu xmm0, [rdi]
        0xc4, 0xe2, 0x7d, 0x33, 0xc0,     // vpmovzxwd ymm0, xmm0
        0xc4, 0xe3, 0x7d, 0x39, 0xc1, 1,  // vextracti128 xmm1, ymm0, 1
        0xc4, 0xe2, 0x79, 0x2b, 0xd1,     // vpackusdw xmm2, xmm0, xmm1
        0xc5, 0xfe, 0x6f, 0x1e,           // vmovdqu ymm3, [rsi]
        0xc5, 0xfe, 0x6f, 0x66, 32,       // vmovdqu ymm4, [rsi+32]
        0xc5, 0xfd, 0xfe, 0xc3,           // vpaddd ymm0, ymm0, ymm3
        0xc4, 0xe2, 0x7d, 0x3b, 0xcc,     // vpminud ymm1, ymm0, ymm4
        0xc5, 0xfd, 0x76, 0xc1,           // vpcmpeqd ymm0, ymm0, ymm1
        0xc4, 0xe3, 0x7d, 0x39, 0xc1, 1,  // vextracti128 xmm1, ymm0, 1
        0xc5, 0xf9, 0x6b, 0xc1,           // vpackssdw xmm0, xmm0, xmm1
        0xc5, 0xf9, 0x71, 0xd0, 15,       // vpsrlw xmm0, xmm0, 15
        0xc5, 0xf9, 0x71, 0xf0, 5,        // vpsllw xmm0, xmm0, 5
        0xc5, 0xe9, 0xfd, 0xc0,           // vpaddw xmm0, xmm2, xmm0
        0xc5, 0xfa, 0x7f, 0x07,           // vmovdqu [rdi], xmm0
        0xcc,
    });
    Words bias{}, limit{};
    bias.fill(0u - 'A');
    limit.fill(25);
    cpu->write(data + 64, std::bit_cast<Ymm>(bias));
    cpu->write(data + 96, std::bit_cast<Ymm>(limit));
    using Text = std::array<char16_t, 32>;
    const Text input{u'@', u'A', u'Z', u'[', u'a', u'z', 0, 0xffff,
                     u'B', u'C', u'D', u'E', u'F', u'G', u'H', u'I',
                     u'J', u'K', u'L', u'M', u'N', u'O', u'P', u'Q',
                     u'R', u'S', u'T', u'U', u'V', u'W', u'X', u'Y'};
    using Bytes = std::array<uint8_t, sizeof(Text)>;
    cpu->write(data, std::bit_cast<Bytes>(input));
    for (unsigned i = 0; i < 64; i += 16) {
        const auto id = cpu->create({.rip = code, .rdi = data + i, .rsi = data + 64});
        check(run(*cpu, id).reason == Reason::service, "UTF-16 lowercase step");
    }
    auto expected = input;
    for (auto& c : expected)
        if (c >= u'A' && c <= u'Z') c += 32;
    Bytes output{};
    cpu->read(data, output);
    check(std::bit_cast<Text>(output) == expected, "UTF-16 ASCII lowercase");
}

void avx2_indexed_memory() {
    constexpr auto edge = data + page;
    const auto bits = pattern(139), mask = pattern(71), guard = pattern(9);
    auto cpu = program({
        0xc5, 0xfe, 0x6f, 0x07,             // vmovdqu (%rdi), %ymm0
        0xc5, 0xfd, 0xdb, 0x44, 0x8a, 0xf8, // vpand -8(%rdx,%rcx,4), %ymm0, %ymm0
        0xc5, 0xfe, 0x7f, 0x47, 0x20,       // vmovdqu %ymm0, 32(%rdi)
        0xcc,
    });
    cpu->write(data, bits);
    cpu->write(edge - 32, mask);
    Ymm expected{};
    for (size_t i = 0; i < expected.size(); ++i) expected[i] = bits[i] & mask[i];
    auto id = cpu->create({.rip = code, .rdi = data, .rdx = edge - 36, .rcx = 3});
    check(run(*cpu, id).trap_pc == code + 15 && read(*cpu, data + 32) == expected,
          "VPAND scaled index and negative displacement");
    id = cpu->create({.rip = code, .rdi = data, .rdx = edge - 35, .rcx = 3});
    auto fault = run(*cpu, id);
    check(fault.reason == Reason::fault && fault.detail == "read_unmapped" &&
          fault.state.rip == code + 4 && fault.fault_address == edge - 31, "VPAND short YMM operand");

    for (uint8_t prefix : {0xfc, 0xfd}) {
        auto logical = program({
            0xc5, 0xfe, 0x6f, 0x07,
            0xc5, prefix, 0x54, 0x8f, 0x03, 0x02, 0, 0, // unaligned disp32, ymm0 -> ymm1
            0xc5, 0xfe, 0x7f, 0x4f, 0x20,
            0xcc,
        });
        logical->write(data, bits);
        logical->write(data + 0x203, mask);
        id = logical->create({.rip = code, .rdi = data});
        check(run(*logical, id).trap_pc == code + 17 && read(*logical, data + 32) == expected,
              "VANDPS/PD unaligned YMM mask");
        id = logical->create({.rip = code, .rdi = edge - 31 - 0x203});
        fault = run(*logical, id);
        check(fault.reason == Reason::fault && fault.state.rip == code + 4 &&
              fault.fault_address == edge - 31, "VANDPS/PD incomplete operand");
    }

    for (uint8_t lane : {0, 1}) {
        auto extract = program({
            0xc5, 0xfe, 0x6f, 0x0f,                   // vmovdqu (%rdi), %ymm1
            0xc4, 0xe3, 0x7d, 0x39, 0x0a, lane,       // vextracti128 $lane, %ymm1, (%rdx)
            0xc5, 0xfe, 0x7f, 0x4f, 0x20,             // vmovdqu %ymm1, 32(%rdi)
            0xcc,
        });
        extract->write(data, bits);
        extract->write(edge - 32, guard);
        auto saved = guard;
        std::copy_n(bits.begin() + 16 * lane, 16, saved.begin() + 16);
        id = extract->create({.rip = code, .rdi = data, .rdx = edge - 16});
        check(run(*extract, id).trap_pc == code + 15 && read(*extract, edge - 32) == saved &&
              read(*extract, data + 32) == bits, "VEXTRACTI128 memory width or source mutation");
        extract->write(edge - 32, guard);
        id = extract->create({.rip = code, .rdi = data, .rdx = edge - 15});
        fault = run(*extract, id);
        check(fault.reason == Reason::fault && fault.detail == "write_unmapped" &&
              fault.state.rip == code + 4 && fault.fault_address == edge - 15 &&
              read(*extract, edge - 32) == guard, "VEXTRACTI128 partial store");
    }

    auto moves = program({
        0xc5, 0xfe, 0x6f, 0x07,             // vmovdqu (%rdi), %ymm0
        0xc5, 0xfa, 0x6f, 0x44, 0x4a, 0xfc, // vmovdqu -4(%rdx,%rcx,2), %xmm0
        0xc5, 0xfa, 0x7f, 0x44, 0x24, 0x08, // vmovdqu %xmm0, 8(%rsp)
        0xc5, 0xfe, 0x7f, 0x47, 0x20,       // vmovdqu %ymm0, 32(%rdi)
        0xcc,
    });
    moves->write(data, bits);
    moves->write(edge - 32, mask);
    moves->write(data + 64, guard);
    id = moves->create({.rip = code, .rsp = data + 64, .rdi = data, .rdx = edge - 18, .rcx = 3});
    Ymm narrow{}, stored = guard;
    std::copy_n(mask.begin() + 16, 16, narrow.begin());
    std::copy_n(narrow.begin(), 16, stored.begin() + 8);
    check(run(*moves, id).trap_pc == code + 21 && read(*moves, data + 32) == narrow &&
          read(*moves, data + 64) == stored, "VMOVDQU XMM SIB width and upper clearing");
    id = moves->create({.rip = code, .rsp = edge - 23, .rdi = data, .rdx = data, .rcx = 3});
    fault = run(*moves, id);
    check(fault.reason == Reason::fault && fault.detail == "write_unmapped" &&
          fault.state.rip == code + 10 && fault.fault_address == edge - 15 &&
          read(*moves, edge - 32) == mask, "VMOVDQU XMM SIB partial store");
}

void stack_xor(bool guarded) {
    const auto lhs = pattern(0xf1), rhs = pattern(0x38);
    constexpr auto end = data + page;
    for (bool wide : {false, true}) for (bool indexed : {false, true}) {
        auto cpu = program({
            0xc5, 0x7e, 0x6f, 0x37, // vmovdqu ymm14, [rdi]
            // vpxor v14, v14, [rsp-56] or [rsp+rcx*2-56]
            0xc5, uint8_t(wide ? 0x0d : 0x09), 0xef, 0x74, uint8_t(indexed ? 0x4c : 0x24), 0xc8,
            0xc5, 0x7e, 0x7f, 0x77, 32, 0xcc
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        const size_t width = wide ? 32 : 16;
        Ymm expected{};
        for (size_t i = 0; i < width; ++i) expected[i] = lhs[i] ^ rhs[i];
        cpu->write(data, lhs);
        auto start = [&](uint64_t operand) {
            const auto sp = operand + 56 - (indexed ? 14 : 0);
            return cpu->create({.rip=code, .rsp=sp, .rdi=data, .rcx=7});
        };
        for (auto operand : {data + 99, end - width}) {
            cpu->write(operand, std::span(rhs).first(width));
            cpu->write(data + 32, lhs);
            const auto id = start(operand);
            const auto step = run(*cpu, id, 2);
            check(step.reason == Reason::budget && step.state.rip == code + 10, "VPXOR stack length");
            check(run(*cpu, id).reason == Reason::service && read(*cpu, data + 32) == expected,
                  "VPXOR stack address, high register alias or upper clearing");
        }
        // Supply the last byte after a fault. Retrying the same instruction
        // must still XOR against the original destination.
        const auto operand = end - width + 1;
        cpu->write(operand, std::span(rhs).first(width - 1));
        cpu->write(data + 32, lhs);
        const auto id = start(operand);
        const auto fault = run(*cpu, id);
        check(fault.reason == Reason::fault && fault.detail == "read_unmapped" &&
              fault.state.rip == code + 4 && fault.fault_address == operand &&
              read(*cpu, data + 32) == lhs, "VPXOR stack short operand");
        cpu->map(end, page, 6);
        cpu->write(end, std::span(rhs).subspan(width - 1, 1));
        check(run(*cpu, id).reason == Reason::service && read(*cpu, data + 32) == expected,
              "VPXOR stack retry after fault");
    }
}

void packed_xor() {
    const Words narrow{UINT32_MAX, 0x8000001e, 0, 42};
    const Words wide{UINT32_MAX, 0x8000001e, 0, 42, 4, 4, 4, 12};
    arithmetic({0xc5, 0xf9, 0xef, 0xd1}, narrow, "VPXOR XMM upper clearing");
    arithmetic({0xc5, 0xf5, 0xef, 0xd0}, wide, "VPXOR YMM register");
    arithmetic({0xc5, 0xf8, 0x57, 0xd0}, {}, "VXORPS identical sources, dirty destination");
    arithmetic({0xc5, 0xf5, 0x57, 0xd1}, {}, "VXORPD identical sources, dirty destination");
    arithmetic({0xc5, 0xed, 0xef, 0xd2}, {}, "VPXOR YMM self");
    arithmetic({0xc5, 0xf9, 0xef, 0x15, 0x0a, 0x10, 0, 0}, narrow, "VPXOR relative");
    arithmetic({0xc4, 0xe1, 0x7d, 0xef, 0x52, 0x20}, wide, "VPXOR base and displacement");

    // The same address admits one 16-byte load but no 32-byte load.
    auto cpu = program({
        0xc5, 0xf9, 0xef, 0x02, // vpxor (%rdx), %xmm0, %xmm0
        0xc5, 0xfd, 0xef, 0x02, // vpxor (%rdx), %ymm0, %ymm0
        0xcc,
    });
    constexpr auto end = data + page - 16;
    cpu->write(end, std::array<uint8_t, 16>{1, 2, 3, 4});
    const auto id = cpu->create({.rip = code, .rdx = end});
    const auto result = run(*cpu, id);
    check(result.reason == Reason::fault && result.detail == "read_unmapped" &&
          result.state.rip == code + 4 && result.fault_address == end, "VPXOR operand width");
    check(std::bit_cast<uint32_t>(cpu->scalar_args(id)[0]) == 0x04030201, "VPXOR partial load");
}

void broadcast_indirect() {
    for (uint8_t opcode : {0x18, 0x58}) {
        auto cpu = program({
            0xc4, 0xe2, 0x79, opcode, 0x07, // broadcast m32 into xmm0
            0xc5, 0xfc, 0x11, 0x02,       // vmovups %ymm0, (%rdx)
            0xcc,
        });
        constexpr uint32_t sample = 0x87654321;
        const auto source = data + page - 4;
        cpu->write(source, std::bit_cast<std::array<uint8_t, 4>>(sample));
        auto id = cpu->create({.rip = code, .rdi = source, .rdx = data});
        check(run(*cpu, id, 3).reason == Reason::service &&
              read(*cpu, data) == std::bit_cast<Ymm>(Words{sample, sample, sample, sample}),
              "indirect broadcast width");
        id = cpu->create({.rip = code, .rdi = source + 1, .rdx = data});
        const auto fault = run(*cpu, id);
        check(fault.reason == Reason::fault && fault.fault_address == source + 1 &&
              fault.detail == "read_unmapped", "indirect broadcast overrun");
    }
}

void dword_loads() {
    auto cpu = program({
        0xc5, 0xfd, 0x76, 0xc0,                        // vpcmpeqd %ymm0, %ymm0, %ymm0
        0xc4, 0xe2, 0x79, 0x58, 0x05, 0xef, 0x1f, 0, 0, // vpbroadcastd 8175(%rip), %xmm0
        0xc5, 0xfc, 0x11, 0x47, 0x00,                  // vmovups %ymm0, 0(%rdi)
        0xc5, 0xfd, 0x76, 0xc0,                        // vpcmpeqd %ymm0, %ymm0, %ymm0
        0xc5, 0xf9, 0x6e, 0x02,                        // vmovd (%rdx), %xmm0
        0xc5, 0xfc, 0x11, 0x47, 0x20,                  // vmovups %ymm0, 32(%rdi)
        0xc5, 0xfd, 0x76, 0xc0,                        // vpcmpeqd %ymm0, %ymm0, %ymm0
        0xc5, 0xf9, 0x6e, 0xc0,                        // vmovd %eax, %xmm0
        0xc5, 0xfc, 0x11, 0x47, 0x40,                  // vmovups %ymm0, 64(%rdi)
        0xcc,
    });
    constexpr uint32_t word = 0x99887766;
    constexpr auto end = data + page - 4;
    cpu->write(end, std::bit_cast<std::array<uint8_t, 4>>(word));
    const auto id = cpu->create({.rip = code, .rax = 0xabcdef1289abcdef, .rdi = data, .rdx = end});
    auto result = run(*cpu, id, 2);
    check(result.reason == Reason::budget && result.state.rip == code + 13, "VPBROADCASTD width");
    result = run(*cpu, id, 8);
    check(result.reason == Reason::service && result.state.rax == 0xabcdef1289abcdef, "VMOVD source");
    check(read(*cpu, data) == std::bit_cast<Ymm>(Words{word, word, word, word}), "VPBROADCASTD lanes");
    check(read(*cpu, data + 32) == std::bit_cast<Ymm>(Words{word}), "VMOVD memory width");
    check(read(*cpu, data + 64) == std::bit_cast<Ymm>(Words{0x89abcdef}), "VMOVD GPR upper bits");
}

void insert_extract() {
    auto cpu = program({
        0xc5, 0xfe, 0x6f, 0x0a,             // vmovdqu (%rdx), %ymm1
        0xc5, 0xed, 0x76, 0xd2,             // vpcmpeqd %ymm2, %ymm2, %ymm2
        0xc4, 0xe3, 0x71, 0x22, 0xd0, 0xfe, // vpinsrd $254, %eax, %xmm1, %xmm2
        0xc4, 0xe3, 0x79, 0x16, 0xd1, 0x86, // vpextrd $134, %xmm2, %ecx
        0xc5, 0xfc, 0x11, 0x57, 0x00,       // vmovups %ymm2, 0(%rdi)
        0xc5, 0xfc, 0x11, 0x4f, 0x20,       // vmovups %ymm1, 32(%rdi)
        0xcc,
    });
    const Words source_words{1, 2, 3, 4, 5, 6, 7, 8};
    cpu->write(data, std::bit_cast<Ymm>(source_words));
    const auto id = cpu->create({.rip = code, .rax = 0x1122334487654321,
                                 .rdi = data + 64, .rdx = data, .rcx = UINT64_MAX});
    const auto result = run(*cpu, id, 7);
    check(result.reason == Reason::service && result.state.rcx == 0x87654321, "VPEXTRD mask or extension");
    check(read(*cpu, data + 64) == std::bit_cast<Ymm>(Words{1, 2, 0x87654321, 4}),
          "VPINSRD mask or upper lanes");
    check(read(*cpu, data + 96) == std::bit_cast<Ymm>(source_words), "VPINSRD changed source");
}

void vector_faults() {
    // A RIP-relative VEX3 source has only its first eight bytes mapped.
    auto cpu = program({0xc4, 0xe2, 0x79, 0x3f, 0x15, 0xef, 0x1f, 0, 0, 0xcc});
    auto id = cpu->create({.rip = code});
    auto result = run(*cpu, id);
    check(result.reason == Reason::fault && result.detail == "read_unmapped" &&
          result.state.rip == code && result.fault_address == data + page - 8, "VEX3 checked source");

    auto store = program({0xc5, 0xf9, 0xd6, 0x07, 0xcc}); // vmovq %xmm0, (%rdi)
    auto original = pattern(15);
    store->write(data + page - 32, original);
    id = store->create({.rip = code, .rdi = data + page - 4});
    result = run(*store, id);
    check(result.reason == Reason::fault && result.detail == "write_unmapped" &&
          result.fault_address == data + page - 4 && read(*store, data + page - 32) == original,
          "partial VMOVQ store");
}

void rewritten_prefix(bool guest_write) {
    auto cpu = unicorn();
    // The privileged rewrite covers execute-only text. Guest stores are
    // possible only on a deliberately writable synthetic code page.
    cpu->map(code, page, guest_write ? 7 : 1);
    cpu->map(data, page, 6);
    constexpr auto body = code + 128, patch = body + 4;
    constexpr std::array<uint8_t, 4> divide{0xc5, 0xfa, 0x5e, 0xc9}; // vdivss %xmm1,%xmm0,%xmm1
    cpu->write(code, std::array<uint8_t, 11>{
        0x48, 0x89, 0xf8,                   // mov %rdi, %rax
        0xcc,
        0xc7, 0x07, 0xc5, 0xfa, 0x5e, 0xc9, // movl $0xc95efac5, (%rdi)
        0xcc,
    });
    cpu->write(body, std::array<uint8_t, 9>{
        0xf3, 0x0f, 0x10, 0x0a, // movss (%rdx), %xmm1
        0x0f, 0x1f, 0x40, 0x00, // nop, replaced before first dispatch here
        0xcc,
    });
    cpu->write(data, std::bit_cast<std::array<uint8_t, 4>>(2.0f));
    const auto writer = cpu->create({.rip = code, .rdi = patch});
    const auto reader = cpu->create({.rip = body, .rdx = data});
    cpu->set_scalar_result(reader, 14.0f);
    // The first non-VEX instruction primes the immutable page, including
    // the as-yet untranslated NOP. The next thread must see its replacement.
    check(run(*cpu, writer, 2).reason == Reason::service, "prefix priming");
    std::array<uint8_t, 4> text{};
    cpu->read(patch, text);
    check(text == std::array<uint8_t, 4>{0x0f, 0x1f, 0x40, 0x00}, "primed text read");
    if (guest_write) {
        check(run(*cpu, writer, 8).reason == Reason::service, "guest code rewrite");
    } else {
        cpu->write(patch, divide);
        std::array<uint8_t, 4> bytes{};
        check(cpu->memory().read(patch, bytes) == CopyResult::protected_access &&
              cpu->memory().write(patch, divide) == CopyResult::protected_access,
              "execute-only guest permissions changed");
    }
    cpu->read(patch, text);
    check(text == divide, "privileged text read after rewrite");
    const auto result = run(*cpu, reader, 2);
    check(result.reason == Reason::budget && result.state.rip == patch + 4,
          "rewritten VEX instruction budget");
    check(cpu->scalar_args(reader) == std::array{14.0f, 7.0f},
          "stale prefix skipped the three-operand VDIVSS correction");
    check(run(*cpu, reader, 1).reason == Reason::service, "resume rewritten VEX");
}

void prefix_collisions() {
    auto cpu = unicorn();
    // The final slot and the first slot are adjacent in guest memory. The
    // third page conflicts with the final slot but has a different prefix.
    constexpr auto last = code + 15 * page;
    constexpr auto first = last + page;
    constexpr auto conflict = last + 16 * page;
    constexpr std::array<uint8_t, 4> divide{0xc5, 0xfa, 0x5e, 0xc9}; // vdivss %xmm1,%xmm0,%xmm1
    constexpr std::array<uint8_t, 9> body{
        0xf3, 0x0f, 0x10, 0x0a, // movss (%rdx), %xmm1
        0x0f, 0x1f, 0x40, 0x00, // nop
        0xcc,
    };
    cpu->map(data, page, 6);
    cpu->write(data, std::bit_cast<std::array<uint8_t, 4>>(2.0f));
    for (auto address : {last, first, conflict}) {
        cpu->map(address, page, 1);
        cpu->write(address, body);
        // Independent patch site. Prime the prefix cache before execution
        // reaches this site so it has no pre-existing translated block.
        cpu->write(address + 64, body);
    }
    cpu->write(conflict + 4, divide);
    auto execute = [&](uint64_t address, float expected) {
        const auto id = cpu->create({.rip = address, .rdx = data});
        cpu->set_scalar_result(id, 14.0f);
        const auto result = run(*cpu, id, 3);
        check(result.reason == Reason::service && result.trap_pc == address + 8 &&
              cpu->scalar_args(id) == std::array{14.0f, expected}, "prefix tag collision or stale rewrite");
    };
    for (int i = 0; i < 2; ++i) {
        execute(last, 2);
        execute(first, 2);
        execute(conflict, 7);
    }
    // One write straddles two cached pages. Both new VEX prefixes must be
    // recognized, including the one on the less recently used page.
    execute(last, 2);
    execute(first, 2);
    std::array<uint8_t, page + 4> patch{};
    cpu->read(last + 68, patch);
    std::copy(divide.begin(), divide.end(), patch.begin());
    std::copy(divide.begin(), divide.end(), patch.begin() + page);
    cpu->write(last + 68, patch);
    execute(last + 64, 7);
    execute(first + 64, 7);
}

void rewritten_operand(bool crosses_page) {
    auto cpu = unicorn();
    cpu->map(code, page, 1);
    cpu->map(data, page, 5);
    cpu->map(source, page, 6);
    const auto body = crosses_page ? data - 7 : code + 64;
    cpu->write(code, std::array<uint8_t, 4>{0x48, 0x89, 0xf8, 0xcc});
    cpu->write(body, std::array<uint8_t, 9>{
        0xf3, 0x0f, 0x10, 0x0a, // movss (%rdx), %xmm1
        0xc5, 0xfa, 0x5e, 0xc8, // vdivss %xmm0,%xmm0,%xmm1
        0xcc,
    });
    check(run(*cpu, cpu->create({.rip = code}), 2).reason == Reason::service, "prime text page");
    // Patch only the ModRM, leaving the cached prefix unchanged. In the
    // split case this byte is the first byte of the next mapping.
    cpu->write(body + 7, std::array<uint8_t, 1>{0xc9});
    for (float divisor : {2.0f, 4.0f}) {
        check(cpu->memory().write(source, std::bit_cast<std::array<uint8_t, 4>>(divisor)) == CopyResult::ok,
              "update divisor");
        const auto id = cpu->create({.rip = body, .rdx = source});
        cpu->set_scalar_result(id, 16.0f);
        check(run(*cpu, id, 3).reason == Reason::service &&
              cpu->scalar_args(id) == std::array{16.0f, 16.0f / divisor}, "stale VEX operand");
    }
}

std::vector<uint8_t> copy_kernel(bool scalar) {
    std::vector<uint8_t> body;
    auto emit = [&](std::initializer_list<uint8_t> bytes) {
        body.insert(body.end(), bytes);
    };
    auto advance = [&](uint8_t slot, uint8_t reg) {
        emit({0x48, 0x8b, 0x45, slot}); // movq local,%rax
        if (scalar) emit({0x48, 0x8b, uint8_t(0xc0 | (reg << 3))});
        else emit({0x48, 0x89, uint8_t(0xc0 | reg)}); // movq %rax,tmp
        emit({0x48, 0x83, uint8_t(0xc0 | reg), 1}); // addq $1,tmp
        emit({0x48, 0x89, uint8_t(0x45 | (reg << 3)), slot}); // movq tmp,local
    };
    advance(256 - 80, 1);
    emit({0x8a, 0x08}); // movb (%rax),%cl
    advance(256 - 64, 2);
    emit({0x88, 0x08}); // movb %cl,(%rax)
    emit({0x8b, 0x45, 256 - 84, 0x83, 0xc0, 0xff}); // load and decrement
    emit({0x89, 0x45, 256 - 84, 0x83, 0xf8, 0}); // store and compare
    emit({0x0f, 0x85, uint8_t(0 - body.size() - 6), 0xff, 0xff, 0xff}); // jne start
    return body;
}

void scoped_backward_move() {
    constexpr size_t count = 9, start = 37, bytes = count*16;
    constexpr uint64_t begin = source+start, loop = code+4;
    std::array<uint8_t,bytes+96> initial{};
    for (size_t i=0; i<initial.size(); ++i) initial[i] = uint8_t(i*23 + i/7);
    auto execute = [&](bool scoped, uint64_t budget, uint64_t stop) {
        auto cpu = program({
            0xc5,0xfc,0x10,0x02,      // seed YMM0, including the upper half
            0xc5,0xf8,0x10,0x41,0xf0, // vmovups -16(%rcx),%xmm0
            0xc5,0xf8,0x11,0x01,      // vmovups %xmm0,(%rcx)
            0x48,0x83,0xc1,0xf0,      // addq $-16,%rcx
            0x48,0x39,0xf9, 0x77,0xee,// cmpq %rdi,%rcx; ja -18
            0x9c,0x58,                // pushfq, pop rax
            0xc5,0xfc,0x11,0x02,0xcc // spill full YMM0 and trap
        });
        if (scoped) enable_scoped_vector_moves(*cpu);
        cpu->map(source,page,6);
        cpu->write(source,initial);
        cpu->write(data,pattern(47));
        const auto id = cpu->create({.rip=code,.rsp=data+page,.rdi=begin,.rdx=data,.rcx=begin+bytes});
        auto result = run(*cpu,id,budget,stop);
        auto expected = initial;
        decltype(initial) actual{};
        if (stop || budget <= 1+5*count) {
            // Pause before the first store, after four iterations and a
            // fifth store, or exactly at the final branch's fallthrough.
            const size_t done = stop ? 0 : (budget-1)/5;
            const size_t stores = done + (!stop && done<count);
            const auto pc = stop ? stop : loop+(done==count ? 18 : 9);
            check(result.reason == (stop ? Reason::stopped : Reason::budget) &&
                  result.state.rip == pc && result.state.rcx == begin+bytes-16*done,
                  "backward move crossed stop or budget");
            const auto pos = start+bytes-16*stores;
            std::copy_n(initial.begin()+pos,16*stores,expected.begin()+pos+16);
            cpu->read(source,actual);
            check(actual == expected, "backward move partial bytes");
            result = run(*cpu,id,128);
        }
        const auto& r = result.state;
        check(result.reason == Reason::service && result.trap_pc == loop+24 && r.rcx == begin &&
              r.rdi == begin && (r.rax & 0x8d5) == 0x44, "backward move exit state");
        std::copy_n(initial.begin()+start,bytes,expected.begin()+start+16);
        cpu->read(source,actual);
        check(actual == expected, "backward move data or sentinel");
        Ymm xmm{};
        std::copy_n(initial.begin()+start,16,xmm.begin());
        const auto spill = read(*cpu,data);
        check(spill == xmm, "backward move XMM value or upper clear");
        return std::tuple{r.rax,r.rcx,actual,spill};
    };
    const auto ordinary = execute(false,128,0);
    check(execute(true,128,0) == ordinary, "backward move disagrees with ordinary execution");
    for (bool scoped : {false,true})
        check(execute(scoped,128,loop+5) == ordinary && execute(scoped,1+4*5+2,0) == ordinary &&
              execute(scoped,1+count*5,0) == ordinary, "backward move resume mismatch");
}

void scoped_vector_compaction() {
    constexpr size_t iterations = 9, start = 39, size = iterations*128;
    constexpr uint64_t cursor = source+start+64;
    std::array<uint8_t,size+96> initial{};
    for (size_t i=0; i<initial.size(); ++i) initial[i] = uint8_t(i*37 + i/17);
    auto execute = [&](bool scoped, uint64_t budget, uint64_t stop) {
        auto cpu = program({
            // Load four vectors from RSI-64 through RSI+63 before any overlapping store.
            0xc5,0xfc,0x10,0x46,0xc0, 0xc5,0xfc,0x10,0x4e,0xe0,
            0xc5,0xfc,0x10,0x16,      0xc5,0xfc,0x10,0x5e,0x20,
            0xc5,0xfc,0x11,0x46,0xb0, 0xc5,0xfc,0x11,0x4e,0xd0,
            0xc5,0xfc,0x11,0x56,0xf0, 0xc5,0xfc,0x11,0x5e,0x10,
            0x48,0x83,0xee,0x80, 0x48,0x83,0xc7,0xf8, 0x75,0xcf, // RSI += 128, RDI -= 8, jne -49
            0x9c,0x58, // pushfq, pop rax
            0xc5,0xfc,0x11,0x02,      0xc5,0xfc,0x11,0x4a,0x20,
            0xc5,0xfc,0x11,0x52,0x40, 0xc5,0xfc,0x11,0x5a,0x60, 0xcc
        });
        if (scoped) enable_scoped_vector_moves(*cpu);
        cpu->map(source,page,6);
        cpu->write(source,initial);
        const auto id = cpu->create({.rip=code,.rsp=data+page,.rdi=iterations*8,.rsi=cursor,.rdx=data});
        auto result = run(*cpu,id,budget,stop);
        auto expected = initial;
        decltype(initial) actual{};
        if (stop || budget < 11*iterations) {
            // Stop after the first store, including after a complete batch.
            const size_t done = stop ? 0 : budget/11;
            check(result.reason == (stop ? Reason::stopped : Reason::budget) &&
                  result.state.rip == code+24 && result.state.rsi == cursor+done*128 &&
                  result.state.rdi == (iterations-done)*8, "compaction crossed stop or budget");
            std::copy_n(initial.begin()+start,done*128+32,expected.begin()+start-16);
            cpu->read(source,actual);
            check(actual == expected, "compaction wrote past partial iteration");
            result = run(*cpu,id,256);
        }
        const auto& r = result.state;
        check(result.reason == Reason::service && result.trap_pc == code+70 &&
              r.rsi == cursor+size && !r.rdi && (r.rax & 0x8d5) == 0x55, "compaction exit state");
        std::copy_n(initial.begin()+start,size,expected.begin()+start-16);
        cpu->read(source,actual);
        check(actual == expected, "compaction data or sentinel");
        std::array<uint8_t,128> vectors{};
        cpu->read(data,vectors);
        check(std::equal(vectors.begin(),vectors.end(),initial.begin()+start+size-128), "compaction final YMMs");
        return std::tuple{r.rax,r.rsi,r.rdi,actual,vectors};
    };
    const auto expected = execute(false,256,0);
    check(execute(true,256,0) == expected, "compaction disagrees with ordinary execution");
    for (bool scoped : {false,true})
        check(execute(scoped,256,code+24) == expected &&
              execute(scoped,16,0) == expected && execute(scoped,38,0) == expected,
              "compaction resume disagrees with ordinary execution");
}

// Emit an original forward-copy kernel with distinct stack offsets. RWX
// code always takes the scalar path and serves as the reference.
void forward_loop(uint64_t from, uint64_t to, uint64_t budget, uint64_t stop = 0) {
    constexpr uint64_t frame = data + 240, counter = frame - 84;
    constexpr uint32_t count = 172;
    auto execute = [&](unsigned flags) {
        auto cpu = unicorn();
        cpu->map(code, page, flags);
        cpu->map(data, page, 6);
        cpu->map(source, page, 6);
        auto body = copy_kernel(false);
        body.push_back(0xcc);
        cpu->write(code, body);
        auto put = [&](uint64_t where, auto value) {
            cpu->write(where, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
        };
        put(counter, count);
        put(counter + 4, from);
        put(counter + 20, to);
        cpu->write(source, pattern(19));
        const auto id = cpu->create({.rip = code, .rbp = frame});
        auto result = run(*cpu, id, budget, stop);
        const auto& r = result.state;
        std::array<uint8_t, page> output{}, stack{};
        cpu->read(source, output);
        cpu->read(data, stack);
        return std::tuple{result.reason, result.detail, result.fault_address, result.trap_pc,
                          r.rip, r.rax, r.rcx, r.rdx, output, stack};
    };
    check(execute(1) == execute(7), "forward byte copy disagrees with scalar execution");
}

// Generate a byte run with independent local offsets. The scalar control
// reverses the encoding of movq %rax,%rdx without changing instruction size.
void byte_runs() {
    constexpr uint64_t frame = data + 256, cursor = frame - 40;
    constexpr uint32_t count = 117;
    constexpr uint8_t value = 0x47;
    constexpr uint64_t initial = 0x123456789abcdef0;
    auto execute = [&](bool scalar, unsigned quantum, uint64_t dst, uint64_t stop, bool secondary = false) {
        std::vector<uint8_t> body{
            0x8a, 0x4d, 256 - 65,        // movb value,%cl
            0x48, 0x8b, 0x45, 256 - 40,  // movq cursor,%rax
            0x48, 0x89, 0xc2,            // movq %rax,%rdx
            0x48, 0x83, 0xc2, 1,         // addq $1,%rdx
            0x48, 0x89, 0x55, 256 - 40,  // movq %rdx,cursor
            0x88, 0x08,                  // movb %cl,(%rax)
            0x8b, 0x45, 256 - 60, 0x83, 0xc0, 0xff, // load and decrement
            0x89, 0x45, 256 - 60, 0x83, 0xf8, 0,    // store and compare
        };
        if (scalar) {
            body[8] = 0x8b;
            body[9] = 0xd0;
        }
        body.insert(body.end(), {0x0f, 0x85, uint8_t(0 - body.size() - 6), 0xff, 0xff, 0xff,
                                 0x9c, 0x41, 0x58, 0xcc}); // jne start; pushfq; pop r8; int3
        auto cpu = unicorn();
        cpu->map(code, page, 1);
        cpu->map(data, page, 6);
        cpu->map(source, page, 6);
        cpu->write(code, body);
        cpu->write(frame - 65, std::array<uint8_t, 1>{value});
        cpu->write(frame - 60, std::bit_cast<std::array<uint8_t, 4>>(count));
        cpu->write(cursor, std::bit_cast<std::array<uint8_t, 8>>(dst));
        auto id = cpu->create({.rip = code, .rsp = data + page, .rcx = initial, .rbp = frame});
        if (secondary) cpu->set_service_stop(id, stop);
        std::vector<std::array<uint64_t, 7>> trace;
        deadline_polls = 0;
        Exit result;
        do {
            result = run(*cpu, id, quantum, secondary ? code + body.size() - 1 : stop);
            const auto& r = result.state;
            trace.push_back({r.rip, r.rsp, r.rax, r.rcx, r.rdx, r.r8, deadline_polls});
            check(trace.size() <= (11 * count + 3) / quantum + 1, "byte run dispatch limit");
        } while (result.reason == Reason::budget);
        std::array<uint8_t, page> output{}, stack{};
        cpu->read(source, output);
        cpu->read(data, stack);
        const auto& r = result.state;
        if (stop) check(result.reason == Reason::stopped && r.rip == stop, "byte run checkpoint");
        else if (dst > source) check(result.reason == Reason::fault && result.fault_address == source + page,
                                     "byte run fault");
        else {
            check(result.reason == Reason::service && result.trap_pc == code + body.size() - 1 &&
                  r.rcx == ((initial & ~uint64_t{255}) | value) && (r.r8 & 0x8d5) == 0x44,
                  "byte run exit or flags");
            if (dst == source) {
                std::array<uint8_t, page> expected{};
                std::fill_n(expected.begin(), count, value);
                check(output == expected && r.rdx == dst + count && !r.rax, "byte run output");
            }
        }
        return std::tuple{std::move(trace), output, stack};
    };
    auto compare = [&](unsigned quantum, uint64_t dst = source, uint64_t stop = 0) {
        fill_batches = 0;
        auto expected = execute(true, quantum, dst, stop);
        check(!fill_batches, "scalar fill control batched");
        check(expected == execute(false, quantum, dst, stop),
              "byte run differs from scalar execution");
        if (stop) check(!fill_batches, "batched across fill checkpoint");
        if (!stop && dst == source && quantum == 2048) check(fill_batches, "eligible fill stayed scalar");
    };
    for (unsigned quantum : {21, 22, 23, 1024, 1045, 1046, 1047, 2048}) compare(quantum);
    compare(2048, source, code + 18); // stop before the store
    check(execute(true, 2048, source, code + 18) == execute(false, 2048, source, code + 18, true) &&
          !fill_batches, "batched across alternate service stop");
    compare(2048, source + page - 95);
    compare(2048, cursor); // first store redirects subsequent writes
}

// Keep code permissions, lengths, guest traffic and dispatches identical.
// Reverse the MOV encoding direction for the scalar control only.
void benchmark_copy() {
    constexpr uint64_t repetitions = 16384, length = 258, quantum = 16384;
    constexpr uint64_t bytes = repetitions * length;
    constexpr uint64_t dispatches = (repetitions * (15 * length + 3)) / quantum + 1;
    constexpr uint64_t frame = data + 240, counter = frame - 84;
    using Clock = std::chrono::steady_clock;
    auto measure = [&](bool scalar, double& elapsed) {
        auto cpu = unicorn();
        cpu->map(code, page, 1);
        cpu->map(data, page, 6);
        cpu->map(source, bytes + page, 6);
        std::vector<uint8_t> program{0xc7, 0x45, 256 - 84, 2, 1, 0, 0}; // movl $258,counter
        auto loop = copy_kernel(scalar);
        program.insert(program.end(), loop.begin(), loop.end());
        program.insert(program.end(), {0xff, 0xcf, 0x75, uint8_t(0 - program.size() - 4), 0xcc}); // dec edi; jne start; int3
        cpu->write(code, program);
        cpu->write(source, pattern(19));
        cpu->write(counter + 4, std::bit_cast<std::array<uint8_t, 8>>(source));
        cpu->write(counter + 20, std::bit_cast<std::array<uint8_t, 8>>(source + 3));
        const auto id = cpu->create({.rip = code, .rdi = repetitions, .rbp = frame});
        std::vector<std::array<uint64_t, 12>> trace;
        trace.reserve(dispatches);
        const auto start = Clock::now();
        for (uint64_t i = 0; i < dispatches; ++i) {
            const auto result = cpu->run(id, quantum, start + 5s);
            const auto& r = result.state;
            trace.push_back({r.rip, r.rsp, r.fs, r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp});
            check(i + 1 < dispatches ? result.reason == Reason::budget :
                  result.reason == Reason::service && result.trap_pc == code + program.size() - 1 && !r.rdi,
                  "unexpected copy benchmark dispatch");
        }
        elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        std::vector<uint8_t> output(bytes + page);
        std::array<uint8_t, page> stack{};
        cpu->read(source, output);
        cpu->read(data, stack);
        const auto seed = pattern(19);
        for (size_t i = 0; i < bytes; ++i)
            check(output[i + 3] == seed[i % 3], "unexpected forward overlap");
        return std::tuple{std::move(trace), std::move(output), stack};
    };
    std::array<double, 5> scalar{}, batched{};
    for (size_t i = 0; i < scalar.size(); ++i) {
        const bool first = i % 2 == 0;
        auto a = measure(first, first ? scalar[i] : batched[i]);
        auto b = measure(!first, first ? batched[i] : scalar[i]);
        check(a == b, "copy benchmark register or memory mismatch");
    }
    std::sort(scalar.begin(), scalar.end());
    std::sort(batched.begin(), batched.end());
    std::cout << "bytes=" << bytes << " quantum=" << quantum << " dispatches=" << dispatches
              << " samples=" << scalar.size() << " scalar_median_ms=" << scalar[2]
              << " batched_median_ms=" << batched[2] << '\n';
}

enum class Scanline { normal, zeros, fault, input_alias, prior_alias, changed_loop, changed_helper, empty };

// Generate the same algorithm with a different MOV direction encoding as
// the scalar control. Compare every dispatch, including in the helper.
auto paeth_run(bool scalar, unsigned length, unsigned quantum, double& elapsed,
               uint64_t checkpoint = 0, unsigned stride = 4, Scanline mode = Scanline::normal) {
    using Clock = std::chrono::steady_clock;
    constexpr auto helper = code + 2 * page, rbp = data + 512, index = rbp - 72;
    const uint64_t size = (length + page - 1) & ~(page - 1);
    const auto input = source, prior = input + size;
    const bool fault = mode == Scanline::fault;
    // Write one byte ahead of a source so a later read must observe the write.
    const auto output = mode == Scanline::input_alias ? input + 1 :
                        mode == Scanline::prior_alias ? prior + 1 :
                        prior + size + (fault ? size - 17 : 0);
    auto cpu = unicorn();
    cpu->map(code, page, 1);
    cpu->map(helper, page, 1);
    cpu->map(data, page, 6);
    cpu->map(source, 3 * size, 6);
    auto loop = paeth::scanline(-72, helper - code - paeth::after_call, 123 - 12).code;
    if (scalar) {
        loop[paeth::after_call] = 0x8b;
        loop[paeth::after_call + 1] = 0xc8;
    }
    // Change one arithmetic operation without changing control-flow offsets.
    // The kernels still run but must never take the predictor shortcut.
    auto predictor = paeth::predictor().code;
    if (mode == Scanline::changed_loop) loop[paeth::after_call + 8] = 0x29; // sub ecx,eax
    if (mode == Scanline::changed_helper) predictor[16] = 0x2b; // sub b,eax
    cpu->write(code, loop);
    cpu->write(code + loop.size(), std::array<uint8_t, 1>{0xcc});
    cpu->write(helper, predictor);
    auto put = [&](uint64_t address, auto value) {
        cpu->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    put(index - 40, mode == Scanline::empty ? stride : length);
    put(index - 32, prior);
    put(index - 24, output);
    put(index - 12, stride);
    put(index, stride);
    put(index + 56, input);
    std::vector<uint8_t> raw(length), up(length), expected(length);
    uint32_t seed = 913;
    auto sample = [&] {
        if (mode == Scanline::zeros) return uint8_t{};
        seed = seed * 1664525u + 1013904223u;
        return uint8_t(seed >> 24);
    };
    for (unsigned i = 0; i < length; ++i) {
        raw[i] = sample();
        up[i] = sample();
        if (i < stride) expected[i] = sample();
        else {
            const int a = expected[i - stride], b = up[i], c = up[i - stride];
            const int da = std::abs(b - c), db = std::abs(a - c), dc = std::abs(a + b - 2*c);
            expected[i] = raw[i] + (da <= db && da <= dc ? a : db <= dc ? b : c);
        }
    }
    cpu->write(input, raw);
    cpu->write(prior, up);
    cpu->write(output, std::span(expected).first(stride));
    const auto id = cpu->create({.rip = code, .rsp = rbp - 256, .rbp = rbp});
    std::vector<std::array<uint64_t, 12>> trace;
    trace.reserve(80 * length / quantum + 2);
    const auto start = Clock::now();
    Exit result;
    do {
        result = cpu->run(id, quantum, start + 5s, checkpoint);
        const auto& r = result.state;
        trace.push_back({r.rip, r.rsp, r.fs, r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp});
        check(trace.size() <= 80 * length / quantum + 2, "scanline dispatch limit");
    } while (result.reason == Reason::budget);
    elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    std::vector<uint8_t> rows(3 * size);
    std::array<uint8_t, page> stack;
    cpu->read(source, rows);
    cpu->read(data, stack);
    if (fault) check(result.reason == Reason::fault && result.fault_address == output + 17, "scanline fault");
    else if (checkpoint) check(result.reason == Reason::stopped && result.state.rip == checkpoint, "scanline stop");
    else {
        check(result.reason == Reason::service && result.trap_pc == code + loop.size(), "scanline exit");
        if (mode == Scanline::normal || mode == Scanline::zeros)
            check(std::equal(expected.begin(), expected.end(), rows.begin() + (output - source)), "scanline output");
    }
    return std::tuple{std::move(trace), std::move(rows), stack};
}

void paeth_tests() {
    double ignored;
    // A zero row takes the 69-instruction left path. After charging the
    // first load, quantum 1094 leaves exactly 69 until the next poll.
    for (unsigned quantum : {1093, 1094, 1095}) {
        deadline_polls = 0;
        auto reference = paeth_run(true, 6, quantum, ignored, 0, 4, Scanline::zeros);
        check(deadline_polls == 1, "scalar Paeth poll count");
        deadline_polls = 0;
        check(reference == paeth_run(false, 6, quantum, ignored, 0, 4, Scanline::zeros),
              "Paeth poll boundary state differs from scalar");
        check(deadline_polls == 1, "batched Paeth poll count");
    }
    auto compare = [&](unsigned budget, uint64_t stop = 0, unsigned stride = 4, Scanline mode = Scanline::normal) {
        auto reference = paeth_run(true, 137, budget, ignored, stop, stride, mode);
        check(reference == paeth_run(false, 137, budget, ignored, stop, stride, mode),
              "Paeth dispatch state differs from scalar");
    };
    for (unsigned budget : {69, 142, 213, 719, 1024, 16384}) compare(budget);
    compare(539, 0, 1);
    compare(1024, code + paeth::after_call);
    compare(1024, code + 2 * page + 28);
    compare(1024, 0, 3, Scanline::fault);
    compare(1024, 0, 0);
    compare(1024, 0, 5);
    for (auto mode : {Scanline::input_alias, Scanline::prior_alias, Scanline::changed_loop,
                      Scanline::changed_helper, Scanline::empty})
        compare(1024, 0, 4, mode);
}

void benchmark_paeth() {
    constexpr unsigned length = 512 * 1024;
    std::array<double, 5> scalar{}, batched{};
    size_t dispatches{};
    for (unsigned i = 0; i < scalar.size(); ++i) {
        const bool first = i % 2 == 0;
        auto a = paeth_run(first, length, 16384, first ? scalar[i] : batched[i]);
        auto b = paeth_run(!first, length, 16384, first ? batched[i] : scalar[i]);
        check(a == b, "scanline benchmark mismatch");
        dispatches = std::get<0>(a).size();
    }
    std::sort(scalar.begin(), scalar.end());
    std::sort(batched.begin(), batched.end());
    std::cout << "bytes=" << length - 4 << " quantum=16384 dispatches=" << dispatches
              << " samples=" << scalar.size() << " scalar_median_ms=" << scalar[2]
              << " batched_median_ms=" << batched[2] << '\n';
}

// The scalar control reverses the ADD encoding. Include all local and
// spill slots in the result, as well as the surviving vector registers.
auto rounds_run(bool scalar, unsigned quantum, double& elapsed, unsigned repeats = 1,
                uint64_t stop = 0, uint64_t table = source, bool changed = false) {
    using Clock = std::chrono::steady_clock;
    constexpr auto rbp = data + 512, helper = code + 2 * page;
    constexpr int slot = -88;
    constexpr auto header = code + 7;
    auto cpu = unicorn();
    cpu->map(code, page, 1);
    cpu->map(helper, page, 1);
    cpu->map(data, page, 6);
    cpu->map(source, page, 4);
    const auto loop = aes_rounds::loop(slot, helper - (header + aes_rounds::after_call));
    auto body = aes_rounds::intrinsic().code;
    if (changed) body[51] = 0xdc; // AESENC
    cpu->write(helper, body);
    std::vector<uint8_t> program{0xc7, 0x45, uint8_t(slot), 1, 0, 0, 0}; // mov $1,index
    program.insert(program.end(), loop.code.begin(), loop.code.end());
    if (scalar) { program[7 + 27] = 0x03; program[7 + 28] = 0xc1; }
    program.insert(program.end(), {0xff, 0xcf, 0x75, uint8_t(0 - program.size() - 4), // dec edi, jne
                                   0xc5, 0xfe, 0x7f, 0x06, 0xc5, 0xfe, 0x7f, 0x4e, 32, 0xcc});
    cpu->write(code, program);
    for (unsigned i = 0; i < 160; i += 32) cpu->write(source + i, pattern(i + 7));
    for (unsigned i = 0; i < 256; i += 32) cpu->write(rbp - 256 + i, pattern(i + 1));
    cpu->write(rbp + slot + 64, std::bit_cast<std::array<uint8_t, 8>>(table));
    const auto id = cpu->create({.rip = code, .rsp = rbp - 128, .rdi = repeats, .rsi = data, .rbp = rbp});
    std::vector<std::array<uint64_t, 6>> trace;
    deadline_polls = 0;
    const auto start = Clock::now();
    for (;;) {
        auto result = cpu->run(id, quantum, start + 5s, stop);
        const auto& r = result.state;
        trace.push_back({r.rip, r.rsp, r.rax, r.rdi, r.rcx, r.rbp});
        if (result.reason == Reason::budget) continue;
        elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        if (stop) check(result.reason == Reason::stopped && r.rip == stop, "AES checkpoint");
        else if (table == source + page - 48) check(result.reason == Reason::fault, "AES operand fault");
        else check(result.reason == Reason::service && result.trap_pc == code + program.size() - 1, "AES loop exit");
        std::array<uint8_t, page> stack{};
        cpu->read(data, stack);
        return std::tuple{std::move(trace), stack, result.detail, result.fault_address, deadline_polls};
    }
}

void rounds_tests() {
    double ignored;
    auto compare = [&](unsigned quantum, uint64_t stop = 0, uint64_t table = source, bool changed = false) {
        round_batches = 0;
        auto expected = rounds_run(true, quantum, ignored, 1, stop, table, changed);
        check(!round_batches, "scalar AES control batched");
        check(expected == rounds_run(false, quantum, ignored, 1, stop, table, changed), "AES rounds differ");
#ifdef __ARM_FEATURE_AES
        if (quantum == 16384) check(round_batches, "eligible AES loop stayed scalar");
#endif
        if (changed || stop || table != source) check(!round_batches, "unsafe AES batch");
    };
    for (unsigned q : {25, 26, 27, 51, 128, 217, 218, 219, 1050, 1242, 1243, 16384}) compare(q);
    compare(4096, code + 7 + 38);
    compare(4096, code + 2 * page + 48);
    compare(4096, 0, source + page - 48);
    compare(4096, 0, data + 300); // aliases frame
    compare(4096, 0, source, true);
}

void benchmark_rounds() {
    constexpr unsigned count = 8192;
    std::array<double, 5> scalar{}, batched{};
    for (size_t i = 0; i < scalar.size(); ++i) {
        const bool first = i % 2 == 0;
        auto a = rounds_run(first, 16384, first ? scalar[i] : batched[i], count);
        auto b = rounds_run(!first, 16384, first ? batched[i] : scalar[i], count);
        check(a == b, "AES benchmark mismatch");
    }
    std::sort(scalar.begin(), scalar.end());
    std::sort(batched.begin(), batched.end());
    std::cout << "rounds=" << count * 9 << " quantum=16384 samples=" << scalar.size()
              << " scalar_median_ms=" << scalar[2] << " batched_median_ms=" << batched[2] << '\n';
}

void unsupported() {
    auto invalid = [](std::initializer_list<uint8_t> bytes) {
        auto cpu = program(bytes);
        auto id = cpu->create({.rip = code, .rdx = data});
        const auto result = run(*cpu, id);
        check(result.reason == Reason::fault && result.detail == "invalid_instruction" &&
              result.state.rip == code, "reserved VEX encoding accepted");
    };
    invalid({0xc5, 0xf4, 0x53, 0xec, 0xcc});       // VRCPPS reserved vvvv
    invalid({0xc4, 0xe2, 0x75, 0x2c, 0xc9, 0xcc}); // VMASKMOVPS load requires memory
    invalid({0xc4, 0xe2, 0x75, 0x2e, 0xc9, 0xcc}); // VMASKMOVPS store requires memory
    invalid({0xc4, 0xe2, 0x75, 0x30, 0xc9, 0xcc}); // VPMOVZXBW reserved vvvv
    invalid({0xc4, 0xe2, 0x71, 0x31, 0x02, 0xcc}); // VPMOVZXBD reserved vvvv
    invalid({0xc4, 0xe2, 0x75, 0x31, 0xc0, 0xcc}); // VPMOVZXBD YMM reserved vvvv
    invalid({0xc5, 0xf6, 0x6f, 0x02, 0xcc});       // VMOVDQU reserved vvvv
    invalid({0xc5, 0xf0, 0x28, 0x02, 0xcc});       // VMOVAPS XMM load reserved vvvv
    invalid({0xc5, 0xf5, 0x6f, 0xc2, 0xcc});       // VMOVDQA load reserved vvvv
    invalid({0xc5, 0xf5, 0x7f, 0xc2, 0xcc});       // VMOVDQA store reserved vvvv
    invalid({0xc5, 0xf1, 0x6e, 0x02, 0xcc});       // VMOVD m32 reserved vvvv
    invalid({0xc4, 0xe3, 0xf1, 0x16, 0xc1, 1, 0xcc}); // VPEXTRQ reserved vvvv
    invalid({0xc4, 0xe3, 0x71, 0x17, 0xc1, 1, 0xcc}); // VEXTRACTPS reserved vvvv
    invalid({0xc4, 0xe3, 0x7d, 0x17, 0xc1, 1, 0xcc}); // VEXTRACTPS reserved L
    invalid({0xc4, 0xe1, 0x72, 0x7e, 0x02, 0xcc}); // VMOVQ reserved vvvv
    invalid({0xc4, 0xe1, 0x7e, 0x7e, 0x02, 0xcc}); // VMOVQ reserved L
    invalid({0xc5, 0xfd, 0x7e, 0xc1, 0xcc});       // VMOVD reserved L
}
}

int main(int argc, char** argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--bench-copy") {
        benchmark_copy();
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--bench-paeth") {
        benchmark_paeth();
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--bench-rounds") {
        benchmark_rounds();
        return 0;
    }
    if (argc != 1) return 2;
#ifdef UC_X86_SCALAR_REGS
    scalar_registers();
#endif
    service_stops();
    packed_differential();
    add_qwords_xmm();
    add_qwords_relative();
    rounds_tests();
    paeth_tests();
    expand_bytes();
    unpack_low();
    interleaved();
    for (bool guarded : {false,true}) aligned_xmm_load(guarded);
    displacements();
    stack_vector_moves();
    wide_sib_controls();
    indexed_single_moves();
    unaligned_double_moves();
    lanes();
    for (bool store : {true, false}) {
        boundary(store, 6);
        boundary(store, 0);
        boundary(store, store ? 4 : 2);
    }
    low_double_store();
    saved_double();
    scalar_moves();
    for (bool guarded : {false, true}) {
        packed_double_lanes(guarded);
        packed_float_xmm(guarded);
        packed_float_lanes(guarded);
        packed_minps(guarded);
        xmm_compare_logic(guarded);
        scalar_less_equal(guarded);
        scalar_minmax_rhs_alias(guarded, false);
        scalar_minmax_rhs_alias(guarded, true);
        scalar_minmax_memory(guarded, false);
        scalar_minmax_memory(guarded, true);
        for (bool maximum : {false, true})
            for (bool memory : {false, true})
                scalar_double_extrema(guarded, maximum, memory);
        scalar_add_divide(guarded);
        scalar_double_distinct(guarded);
        scalar_double_divisor_alias(guarded);
        scalar_double_rhs_alias(guarded);
        scoped_divide(guarded);
        scoped_divide_operands(guarded);
        scoped_scalar_modes(guarded);
        scoped_double_modes(guarded);
        vector_and_alias(guarded);
        scoped_packed_modes(guarded);
        reciprocal_estimates(guarded);
        masked_float_memory(guarded);
        scoped_equality(guarded);
        scoped_compare_mask(guarded);
        scalar_register_merge(guarded);
        extract_ps(guarded);
        subtract_unpack(guarded);
        unpack_high_and_merge(guarded);
        unpack_qwords(guarded);
        scalar_multiply_indexed(guarded);
        scalar_subtract_alias(guarded);
        scalar_binary_page_edge(guarded);
        scalar_multiply_rhs_alias(guarded);
        packed_fma_registers<float>(guarded);
        packed_fma_registers<double>(guarded);
        vex3_scalar_registers(guarded);
        scalar_fma(guarded);
        scalar_fma_double(guarded);
        scalar_fma_memory(guarded);
        signed_dword_shifts(guarded);
        unsigned_dword_products(guarded);
        packed_byte_add_memory(guarded);
        unsigned_word_minimum(guarded);
        blend_byte_mask_alias(guarded);
        packed_byte_equality(guarded);
        stack_xor(guarded);
        variable_qword_shifts(guarded);
        equal_qword_compare(guarded);
        signed_qword_compare(guarded);
        duplicate_registers(guarded);
        permute_dwords(guarded);
        widen_unsigned_bytes(guarded);
        widen_signed<int8_t, int16_t>(guarded, 0x20);
        widen_signed<int8_t, int32_t>(guarded, 0x21);
        widen_signed<int8_t, int64_t>(guarded, 0x22);
        widen_signed<int16_t, int32_t>(guarded, 0x23);
        widen_signed<int16_t, int64_t>(guarded, 0x24);
        widen_signed<int32_t, int64_t>(guarded, 0x25);
        bytes_to_dwords(guarded);
        rectangle_mask(guarded);
        blend_dwords(guarded);
        extract_float_half(guarded);
        immediate_xmm_shifts(guarded);
    }
    integer_lanes();
    packed_float_boundaries();
    aligned_integer_moves();
    immediate_integer_shifts();
    blend_high_byte_mask();
    signed_word_shifts();
    scalar_integer_transfers();
    integer_and_memory();
    avx2_integer_moves();
    blend_variable_pd();
    avx2_integer_registers();
    avx2_utf16_ascii_lowercase();
    avx2_indexed_memory();
    packed_xor();
    broadcast_indirect();
    dword_loads();
    insert_extract();
    vector_faults();
    rewritten_prefix(false);
    rewritten_prefix(true);
    prefix_collisions();
    rewritten_operand(false);
    rewritten_operand(true);
    byte_runs();
    scoped_vector_compaction();
    scoped_backward_move();
    for (unsigned budget : {29, 30, 45, 56, 1024, 2048, 2580, 2581})
        forward_loop(source, source + 3, budget);
    forward_loop(source, source + 512, 3000);
    forward_loop(source + 7, source, 3000);
    forward_loop(source, source + 3, 3000, code + 32);
    forward_loop(source, source + page - 75, 3000); // destination fault
    forward_loop(source + page - 75, source, 3000); // source fault
    forward_loop(source, data + 156, 3000); // aliases counter
    unsupported();
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
