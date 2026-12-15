#pragma once
#include "runtime/agc_vertex_copy.hpp"
#include "services/memory.hpp"

inline void test_tail_copy() {
    using namespace ps5;
    constexpr uint64_t base = 0x100020000, top = base + 4 * 1024 * 1024, source = top - 12288 - 512;
    constexpr uint64_t frame = 0x100008, dcb = 0x101000, bias = 0x800000;
    auto engine = cpu::unicorn();
    engine->map(frame - 8, 16384, 6);
    engine->map(base, top - base, 6);
    engine->protect_data(base, top - base, 6);
    auto put = [&](uint64_t address, uint64_t value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, 8>>(value));
    };
    cpu::Registers copy{};
    copy.rsp = frame;
    copy.rbp = frame + 0x28;
    copy.rsi = source;
    copy.rdi = source - 512;
    copy.rdx = 512;
    put(dcb, base);
    put(dcb + 8, top);
    put(dcb + 16, base + 1024);
    put(dcb + 24, copy.rdi);
    put(frame + 0x28, frame + 0x58);
    put(frame + 0x30, bias + 0x24ee9);
    put(frame + 0x58, frame + 0x98);
    put(frame + 0x60, bias + 0x1a242);
    put(frame + 0x98, frame + 0xc8);
    put(frame + 0xa0, bias + 0x261d56);
    put(frame + 0xc8, frame + 0x138);
    put(frame + 0xd0, bias + 0x26236f);
    put(frame + 0x138, frame + 0x1b8);
    put(frame + 0x140, bias + 0x263b32);
    runtime::VertexDescriptors staged{};
    staged.fill(0x98);
    engine->write(source, staged);
    auto valid = [&] { return runtime::valid_tail_copy(*engine, copy, bias, dcb, base, base + 1024, staged); };
    if (!valid()) throw std::runtime_error("tail copy rejected");
    for (auto field : {&cpu::Registers::rdi, &cpu::Registers::rsi, &cpu::Registers::rdx,
                       &cpu::Registers::rsp, &cpu::Registers::rbp}) {
        ++(copy.*field);
        if (valid()) throw std::runtime_error("changed tail copy accepted");
        --(copy.*field);
    }
    for (auto address : {dcb, dcb + 8, dcb + 16, dcb + 24, source, source + 31, frame + 0x28,
                         frame + 0x30, frame + 0x58, frame + 0x60, frame + 0x98, frame + 0xa0,
                         frame + 0xc8, frame + 0xd0, frame + 0x138, frame + 0x140}) {
        std::array<uint8_t, 1> original{};
        engine->read(address, original);
        engine->write(address, std::array{uint8_t(original[0] ^ 1)});
        if (valid()) throw std::runtime_error("mutated tail copy accepted");
        engine->write(address, original);
    }

    std::array<uint8_t, 512> block{}, after{};
    block.fill(0x93);
    std::copy(staged.begin(), staged.end(), block.begin());
    engine->write(source, block);
    if (!valid() || services::guest_memcpy(engine->memory(), copy.rdi, copy.rsi, copy.rdx) != copy.rdi)
        throw std::runtime_error("wrong descriptor block return");
    for (auto address : {copy.rdi, copy.rsi}) {
        engine->read(address, after);
        if (after != block) throw std::runtime_error("wrong descriptor block contents");
    }
    put(dcb + 16, copy.rdi + 4);
    if (runtime::valid_tail_copy(*engine, copy, bias, dcb, base, copy.rdi + 4, staged))
        throw std::runtime_error("tail copy overlaps commands");

    // The next primitive update starts from the streamed views. A
    // still-valid original allocation must not be accepted in their place.
    put(dcb + 16, base + 1024);
    put(frame + 0xd0, bias + 0x2623d6);
    copy.rsi = source - 512;
    copy.rdi = source - 1024;
    put(dcb + 24, copy.rdi);
    auto streamed = staged;
    streamed.front() ^= 1;
    engine->write(copy.rsi, streamed);
    auto following = [&] {
        return runtime::valid_tail_copy(*engine, copy, bias, dcb, base, base + 1024, streamed, true);
    };
    if (!following() || valid()) throw std::runtime_error("streamed tail copy rejected");
    for (auto address : {copy.rsi, copy.rsi + 31, frame + 0xd0, dcb + 16, dcb + 24}) {
        std::array<uint8_t, 1> before{};
        engine->read(address, before);
        engine->write(address, std::array{uint8_t(before[0] ^ 1)});
        if (following()) throw std::runtime_error("changed streamed block accepted");
        engine->write(address, before);
    }
    if (services::guest_memcpy(engine->memory(), copy.rdi, copy.rsi, copy.rdx) != copy.rdi)
        throw std::runtime_error("wrong streamed tail return");
    engine->read(source, after);
    if (after != block) throw std::runtime_error("original block modified by streamed copy");
    std::copy(streamed.begin(), streamed.end(), block.begin());
    for (auto address : {copy.rdi, copy.rsi}) {
        engine->read(address, after);
        if (after != block) throw std::runtime_error("wrong streamed tail contents");
    }
}
