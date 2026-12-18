#pragma once
#include "runtime/agc_prim_tail.hpp"

inline void test_agc_prim_tail() {
    using namespace ps5;
    constexpr uint64_t base = 0x100000, wrapper = base + 0x800;
    auto engine = cpu::unicorn();
    engine->map(base, 16384, 1);
    auto emit = [&](uint64_t pc, uint8_t opcode, int32_t displacement) {
        std::array<uint8_t, 5> code{opcode};
        std::memcpy(code.data() + 1, &displacement, sizeof(displacement));
        engine->write(pc, code);
    };
    const auto call = wrapper + 0x4a, jump = wrapper + 0x73;
    const auto interpolant = call + 5 - 0x200, primitive = jump + 5 - 0x180;
    auto valid = [&] { return runtime::valid_prim_tail(*engine, wrapper, interpolant, primitive); };
    emit(call, 0xe8, -0x200);
    emit(jump, 0xe9, -0x180);
    if (!valid() || runtime::valid_prim_tail(*engine, wrapper, interpolant + 1, primitive) ||
        runtime::valid_prim_tail(*engine, wrapper, interpolant, primitive + 1) ||
        runtime::valid_prim_tail(*engine, UINT64_MAX - 0x77, interpolant, primitive) ||
        runtime::valid_prim_tail(*engine, base + 16384, interpolant, primitive))
        throw std::runtime_error("invalid primitive tail target checks");
    emit(call, 0xe9, -0x200);
    if (valid()) throw std::runtime_error("jump to interpolant accepted");
    emit(call, 0xe8, -0x200);
    emit(jump, 0xe8, -0x180);
    if (valid()) throw std::runtime_error("call instead of primitive tail jump accepted");
    emit(jump, 0xe9, 0x100);
    if (!runtime::valid_prim_tail(*engine, wrapper, interpolant, jump + 5 + 0x100))
        throw std::runtime_error("forward primitive tail rejected");
    emit(call, 0xe8, INT32_MIN);
    if (runtime::valid_prim_tail(*engine, wrapper, call + 5 - 0x80000000ull, jump + 5 + 0x100))
        throw std::runtime_error("wrapped interpolant target accepted");

    constexpr uint64_t helper = base + 0x500, interp = helper - 0x70;
    constexpr uint64_t plt = base + 0x900, slot = base + 0x2000, end = base + 0x1000;
    auto rel = [](uint64_t next, uint64_t target) { return int32_t(int64_t(target) - int64_t(next)); };
    auto emit6 = [&](uint64_t at, uint8_t first, uint8_t second, uint64_t target) {
        std::array<uint8_t, 6> code{first, second};
        const auto displacement = rel(at + code.size(), target);
        std::memcpy(code.data() + 2, &displacement, sizeof(displacement));
        engine->write(at, code);
    };
    emit(call, 0xe8, rel(call + 5, interp));
    emit(jump, 0xe9, rel(jump + 5, helper));
    emit6(wrapper + 30, 0x0f, 0x84, base + 0x980);
    emit6(helper + 30, 0x0f, 0x84, plt);
    emit6(plt, 0xff, 0x25, slot);
    auto dynamic = [&] { return runtime::dynamic_prim_tail_helper(*engine, wrapper, slot, base, end); };
    if (runtime::conditional_prim_slot(*engine, wrapper, slot, base, end) ||
        !runtime::conditional_prim_slot(*engine, helper, slot, base, end) || dynamic() != helper)
        throw std::runtime_error("primitive outer wrapper qualified the wrong conditional branch");
    emit6(plt, 0xff, 0x25, slot + 8);
    if (dynamic()) throw std::runtime_error("primitive wrapper accepted wrong PLT slot");
    emit6(plt, 0xff, 0x25, slot);
    emit(call, 0xe8, rel(call + 5, interp + 1));
    if (dynamic()) throw std::runtime_error("primitive wrapper accepted wrong interpolant edge");
    emit(call, 0xe8, rel(call + 5, interp));
    emit6(helper + 30, 0x0f, 0x84, end);
    if (dynamic()) throw std::runtime_error("primitive wrapper accepted out-of-text PLT");
}
