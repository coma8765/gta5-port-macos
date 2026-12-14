#pragma once

#include "instruction_pattern.hpp"

namespace ps5::cpu::aes_rounds {
// Generate a loop of VAESDEC intrinsics. Match all frame operands and
// both branches, and independently validate the direct call target.
constexpr unsigned width = 57, after_call = 38;
constexpr auto loop(int slot, int32_t delta) {
    Pattern<width> p;
    const auto index = uint8_t(slot), state = uint8_t(slot + 40);
    p.emit({0x83, 0x7d, index, 10}); // cmp $10,index
    p.emit({0x0f, 0x83}); p.branch(width); // jae exit
    p.emit({0xc5, 0xfa, 0x6f, 0x45, state}); // vmovdqu state,xmm0
    p.emit({0x48, 0x8b, 0x45, uint8_t(slot + 64)}); // mov table,rax
    p.emit({0x8b, 0x4d, index}); // mov index,ecx
    p.emit({0x48, 0xc1, 0xe1, 4}); // shl $4,rcx
    p.emit({0x48, 0x01, 0xc8}); // add rcx,rax
    p.emit({0xc5, 0xfa, 0x6f, 0x08}); // vmovdqu (rax),xmm1
    p.emit({0xe8}); p.word(delta);
    p.emit({0xc5, 0xfa, 0x7f, 0x45, state}); // vmovdqu xmm0,state
    p.emit({0x8b, 0x45, index, 0x83, 0xc0, 1, 0x89, 0x45, index}); // ++index
    p.emit({0xe9}); p.branch(0);
    return p;
}

constexpr auto intrinsic() {
    Pattern<54> p;
    auto move = [&](bool store, unsigned reg, int slot) {
        p.emit({0xc5, 0xfa, uint8_t(store ? 0x7f : 0x6f), uint8_t(0x44 | (reg << 3)), 0x24, uint8_t(slot)});
    };
    move(true, 0, -56); move(true, 1, -72);
    move(false, 1, -56); move(false, 0, -72);
    move(true, 1, -24); move(true, 0, -40);
    move(false, 0, -24); move(false, 1, -40);
    p.emit({0xc4, 0xe2, 0x79, 0xde, 0xc1, 0xc3}); // vaesdec xmm1,xmm0,xmm0 then ret
    return p;
}
static_assert(loop(-80, 0).cursor == width && intrinsic().cursor == 54);
}
