#pragma once
#include "native_reference.hpp"

// Check SSE4a immediate register selection and field semantics against
// independently specified operands and a bit-at-a-time copy.
inline void check_insertq(uc_engine* u, uint64_t pc) {
    using namespace native_reference;
    struct Case {
        uint8_t bytes[7];
        unsigned size, dst{}, src{}, length{}, start{};
    };
    constexpr Case cases[]{
        {{0xf2,0x0f,0x78,0xc1,0,0}, 6,0,1,64,0},
        {{0xf2,0x0f,0x78,0xc1,16,32}, 6,0,1,16,32},
        {{0xf2,0x0f,0x78,0xc0,1,63}, 6,0,0,1,63},
        {{0xf2,0x45,0x0f,0x78,0xd3,0xc8,0xf8}, 7,10,11,8,56},
        {{0xf2,0x44,0x0f,0x78,0xc1,13,5}, 7,8,1,13,5},
        {{0xf2,0x41,0x0f,0x78,0xc2,63,1}, 7,0,10,63,1},
        {{0x66,0x0f,0x78,0xc1,16,32}, 6,1,1,16,32},
        {{0x66,0x41,0x0f,0x78,0xc2,0xc8,0xf8}, 7,10,10,8,56},
        {{0x66,0x0f,0x78,0xc0,0,0}, 6,0,0,64,0},
        // Zero expected length marks an undefined field or a non-register
        // encoding. The correction must delegate without changing state.
        {{0xf2,0x0f,0x78,0xc1,0,1}, 6},
        {{0xf2,0x0f,0x78,0xc1,2,63}, 6},
        {{0xf2,0x45,0x0f,0x78,0x07,8,0}, 7},
        {{0x66,0x0f,0x78,0xc9,8,0}, 6},
        {{0x66,0x0f,0x78,0xc2,0,1}, 6},
    };
    Memory mem{u, pc, 1024};
    for (const auto& c : cases) {
        std::array<uint64_t, 4> expected[16];
        for (unsigned i = 0; i < 16; ++i) {
            expected[i] = {0x0123456789abcdefULL ^ (i * 0x0101010101010101ULL),
                           0x10203040 + i, 0x50607080 + i, 0x90a0b0c0 + i};
            check(uc_reg_write(u, UC_X86_REG_YMM0 + i, expected[i].data()));
        }
        const auto input = expected[c.src][0];
        auto& output = expected[c.dst][0];
        const bool extract = c.bytes[0] == 0x66;
        if (extract && c.length) output = 0;
        for (unsigned j = 0; j < c.length; ++j) {
            const uint64_t bit = uint64_t{1} << (extract ? j : c.start + j);
            if ((input >> (extract ? c.start + j : j)) & 1) output |= bit;
            else output &= ~bit;
        }
        check(uc_mem_write(u, pc, c.bytes, c.size));
        const auto step = correct_vex(u, mem, pc, c.size);
        if (step.fault || step.next != (c.length ? pc + c.size : 0) || (!c.length && step.detail))
            throw std::runtime_error("incorrect SSE4a correction boundary");
        for (unsigned i = 0; i < 16; ++i) {
            std::array<uint64_t, 4> actual;
            check(uc_reg_read(u, UC_X86_REG_YMM0 + i, actual.data()));
            if (actual != expected[i]) throw std::runtime_error("incorrect SSE4a register");
        }
        pc += 16;
    }
}
