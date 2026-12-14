#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <cstddef>
#include <initializer_list>

// Restricted x86-64 instruction templates for the PNG Paeth predictor.
// Derive stack operands and direct relative branches from local parameters.
// No guest addresses, source bytes, symbols or title identifiers are needed.
namespace ps5::cpu::paeth {
template<size_t N> struct Pattern {
    std::array<uint8_t, N> code{};
    unsigned cursor{};
    constexpr void emit(std::initializer_list<uint8_t> instruction) {
        for (auto byte : instruction) code.at(cursor++) = byte;
    }
    constexpr void word(int32_t value) {
        for (auto byte : std::bit_cast<std::array<uint8_t, 4>>(value)) code.at(cursor++) = byte;
    }
    constexpr void branch(unsigned target) { word(int32_t(target) - int32_t(cursor + 4)); }
};

constexpr auto predictor() {
    Pattern<166> p;
    // Signed 32-bit operands at disp8(%rsp). All slots are defined
    // unconditionally, including the result via exactly one selection.
    auto spill = [&](unsigned reg, int d) { p.emit({0x89, uint8_t(0x44 | (reg << 3)), 0x24, uint8_t(d)}); };
    auto apply = [&](uint8_t op, int d) { p.emit({op, 0x44, 0x24, uint8_t(d)}); };
    auto load = [&](int d) { apply(0x8b, d); };
    auto greater = [&](int a, int b, unsigned target) {
        load(a);
        apply(0x3b, b);
        p.emit({0x0f, 0x8f});
        p.branch(target);
    };
    constexpr unsigned second = 126, third = 153, done = 161;
    auto choose = [&](int slot) {
        load(slot);
        spill(0, -4);
        if (slot != -16) {
            p.emit({0xe9});
            p.branch(done);
        }
    };
    spill(7, -8); spill(6, -12); spill(2, -16); // edi, esi, edx
    load(-8); apply(0x03, -12); apply(0x2b, -16); spill(0, -20);
    for (int d : {-8, -12, -16}) {
        load(-20); apply(0x2b, d);
        p.emit({0x89, 0xc1}); // mov eax,ecx
        p.emit({0xf7, 0xd9}); // neg ecx
        p.emit({0x0f, 0x49, 0xc1}); // cmovns ecx,eax
        spill(0, d - 16);
    }
    greater(-24, -28, second); greater(-24, -32, second); choose(-8);
    greater(-28, -32, third); choose(-12);
    choose(-16); load(-4); p.emit({0xc3});
    return p;
}

constexpr unsigned after_call = 81;
constexpr auto scanline(int index, int32_t relative_call, int32_t exit) {
    Pattern<123> p;
    auto local = [&](uint8_t op, uint8_t modrm, int d) { p.emit({op, modrm, uint8_t(index + d)}); };
    auto pointer = [&](int d) { p.emit({0x48}); local(0x8b, 0x45, d); };
    auto position = [&] { p.emit({0x48}); local(0x63, 0x4d, 0); };
    auto previous = [&] {
        local(0x8b, 0x4d, 0); local(0x2b, 0x4d, -12); // index - stride
        p.emit({0x48, 0x63, 0xc9});
    };
    auto sample = [&](unsigned reg) { p.emit({0x0f, 0xb6, uint8_t(4 | (reg << 3)), 0x08}); };
    local(0x8b, 0x45, 0); local(0x3b, 0x45, -40); // signed loop bound
    p.emit({0x0f, 0x8d}); p.word(exit);
    pointer(56); position(); sample(0);
    p.emit({0x89, 0x85}); p.word(index - 108); // save unfiltered input byte
    pointer(-24); previous(); sample(7);
    pointer(-32); position(); sample(6);
    pointer(-32); previous(); sample(2);
    p.emit({0xe8}); p.word(relative_call);
    p.emit({0x89, 0xc1}); // mov eax,ecx
    p.emit({0x8b, 0x85}); p.word(index - 108);
    p.emit({0x01, 0xc8}); p.emit({0x25}); p.word(255); // add and mask
    p.emit({0x88, 0xc2});
    pointer(-24); position(); p.emit({0x88, 0x14, 0x08});
    local(0x8b, 0x45, 0); p.emit({0x83, 0xc0, 1}); local(0x89, 0x45, 0);
    p.emit({0xe9}); p.branch(0);
    return p;
}
static_assert(predictor().cursor == 166 && scanline(-72, 0, 0).cursor == 123);
}
