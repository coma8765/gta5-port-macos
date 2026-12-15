#pragma once
#include "runtime/agc_scratch.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <initializer_list>
#include <stdexcept>

inline auto test_agc_scratch_variant(bool surface) {
    using namespace ps5;
    using runtime::ScratchOp;
    constexpr uint64_t bias = 0x800000, callback = bias + 0x22bb0;
    constexpr uint64_t frame = 0x101810, desc = frame - 0x468, bottom = desc + 56, top = bottom + 0x400;
    auto engine = cpu::unicorn();
    engine->map(0x100000, 16384, 6);
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    std::array<uint64_t, 7> state{bottom, top, bottom, top, callback, 0, 0xa5a5a5a500000000ull};
    std::array<uint32_t, 256> words{};
    words.fill(0xcdcdcdcd);
    put(desc, state);
    put(bottom, words);
    auto verify = [&] {
        std::array<uint8_t, sizeof(state)> descriptor{};
        std::array<uint8_t, sizeof(words)> packets{};
        engine->read(desc, descriptor);
        engine->read(bottom, packets);
        if (descriptor != std::bit_cast<decltype(descriptor)>(state) ||
            packets != std::bit_cast<decltype(packets)>(words) || engine->gpu_readable(bottom, 4))
            throw std::runtime_error("wrong scratch packet, cursor or GPU visibility");
    };
    auto reject = [&](ScratchOp op, cpu::Registers args, bool mismatch = false) {
        try {
            runtime::agc_scratch(*engine, args, op, desc, callback, surface != mismatch);
        } catch (const std::runtime_error&) {
            verify();
            return;
        }
        throw std::runtime_error("invalid scratch command accepted");
    };
    auto emit = [&](ScratchOp op, cpu::Registers args, std::initializer_list<uint32_t> expected) {
        if (runtime::agc_scratch(*engine, args, op, desc, callback, surface) != state[2])
            throw std::runtime_error("wrong scratch packet pointer");
        std::copy(expected.begin(), expected.end(), words.begin() + (state[2] - bottom) / 4);
        state[2] += 4 * expected.size();
        verify();
    };

    const cpu::Registers nop{.rsp = frame - 0x488, .rdi = desc, .rsi = 10, .rbp = frame};
    for (unsigned field : {2, 4, 6}) {
        state[field] += 4;
        put(desc, state);
        reject(ScratchOp::nop, nop);
        state[field] -= 4;
        put(desc, state);
    }
    auto bad = nop;
    bad.rdi += 8;
    reject(ScratchOp::nop, bad);
    bad = nop;
    bad.rsi = 9;
    reject(ScratchOp::nop, bad);
    emit(ScratchOp::nop, nop, {0xc0081000, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    reject(ScratchOp::nop, nop);

    const cpu::Registers write{.rsp = frame - 0x498, .rdi = desc, .rsi = 4,
        .r8 = desc - 4, .r9 = 1, .rbp = frame};
    put(write.rsp + 8, std::array<uint64_t, 2>{0, 1});
    put(write.r8, 1u);
    reject(ScratchOp::write, write);
    put(write.r8, 0u);
    put(write.rsp + 16, uint64_t{0});
    reject(ScratchOp::write, write);
    put(write.rsp + 16, uint64_t{1});
    emit(ScratchOp::write, write, {0xc0033700, 0x100200, 0, 0, 0});

    const cpu::Registers release{.rsp = frame - 0x4f8, .rdi = desc, .rsi = surface ? 0x2du : 0x14u, .rcx = 1,
        .rbp = frame - 0x4f8 + 0x48};
    put(release.rsp + 8, std::array<uint64_t, 6>{1, 1, 0, 1, 0, 0});
    put(release.rbp, frame);
    put(release.rbp + 8, bias + 0x32c2e);
    reject(ScratchOp::release, release);
    put(release.rbp + 8, bias + 0x32c2d);
    reject(ScratchOp::release, release, true);
    emit(ScratchOp::release, release, {0xc0064900, surface ? 0x52du : 0x514u, 0x20010000, 0, 0, 1, 0, 0});

    const cpu::Registers wait{.rsp = frame - 0x4a8, .rdi = desc, .rdx = 3, .rbp = frame};
    put(wait.rsp + 8, std::array<uint64_t, 3>{1, 0xffffffff, 0x180});
    reject(ScratchOp::wait, wait);
    put(wait.rsp + 24, uint64_t{0x190});
    reject(ScratchOp::wait, wait, true);
    emit(ScratchOp::wait, wait, {0xc0027904, 0x342, 0xc8010000, 0, 0xc0053c00, 0x13, 0, 0,
                                 1, 0xffffffff, 0x19, 0xc0017904, 0x342, 0xc8000000});
    std::array<uint8_t, sizeof(runtime::scratch_words)> actual{};
    engine->read(bottom, actual);
    return std::bit_cast<std::array<uint32_t, runtime::scratch_words.size()>>(actual);
}

inline void test_agc_scratch() {
    test_agc_scratch_variant(false);
    test_agc_scratch_variant(true);
}
