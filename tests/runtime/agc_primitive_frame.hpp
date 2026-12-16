#pragma once
#include "runtime/agc_pixel_frame.hpp"
#include "runtime/agc_direct.hpp"
#include "runtime/agc_payload.hpp"

inline void test_primitive_frame() {
    using namespace ps5;
    constexpr uint64_t sp = 0x100008, bias = 0x200000;
    auto engine = cpu::unicorn();
    engine->map(sp - 8, 16384, 6);
    auto put = [&](uint64_t offset, uint64_t value) {
        engine->write(sp + offset, std::bit_cast<std::array<uint8_t, 8>>(value));
    };
    constexpr std::array frames{
        std::array{0x68, 0x98, 0x24edd},
        std::array{0x98, 0xd8, 0x1a242},
        std::array{0xd8, 0x108, 0x261d56},
        std::array{0x108, 0x178, 0x26236f},
        std::array{0x178, 0x1f8, 0x263b32}};
    for (auto [offset, parent, resume] : frames) {
        put(offset, sp + parent);
        put(offset + 8, bias + resume);
    }
    auto valid = [&] { return runtime::valid_primitive_frame(*engine, sp, bias); };
    if (runtime::valid_pixel_frame(*engine, sp, bias) ||
        runtime::valid_primitive_frame(*engine, sp, 0) ||
        runtime::valid_primitive_frame(*engine, sp, UINT64_MAX - 0x263b31) ||
        runtime::valid_primitive_frame(*engine, UINT64_MAX - 0x1f7, bias) ||
        runtime::valid_primitive_frame(*engine, sp + 16384, bias))
        throw std::runtime_error("invalid primitive update frame accepted");
    if (!valid()) throw std::runtime_error("primitive update frame rejected");
    for (auto [offset, parent, resume] : frames) {
        put(offset, sp + parent + 8);
        if (valid()) throw std::runtime_error("changed primitive update parent accepted");
        put(offset, sp + parent);
        put(offset + 8, bias + resume + 1);
        if (valid()) throw std::runtime_error("changed primitive update return accepted");
        put(offset + 8, bias + resume);
    }

    // A reservation with exactly twelve words free must preserve the
    // caller's payload, then publish its address only to the output slot.
    constexpr uint64_t base = 0x300000, dcb = sp + 0x400;
    engine->map(base, 16384, 6);
    engine->protect_data(base, 16384, 6);
    const std::array<uint64_t, 7> descriptor{base, base + 16384, base, base + 56, 0, 0, 0};
    engine->write(dcb, std::bit_cast<std::array<uint8_t, sizeof(descriptor)>>(descriptor));
    std::array<uint8_t, 48> payload{};
    payload.fill(0xa7);
    engine->write(base + 8, payload);
    cpu::Registers reserve{};
    reserve.rsp = sp;
    reserve.rdi = dcb;
    reserve.rsi = 0x8c;
    reserve.rcx = 12;
    if (runtime::agc_primitive_reserve(*engine, reserve, base) != base)
        throw std::runtime_error("wrong primitive update packet");
    cpu::Registers lookup{};
    lookup.rsp = sp + 32;
    lookup.rdi = sp + 48;
    lookup.rsi = base;
    lookup.rdx = 1;
    put(40, base);
    if (!valid() || runtime::agc_payload(*engine, lookup, 0x8c))
        throw std::runtime_error("primitive payload lookup rejected");
    std::array<uint8_t, 8> output{}, cursor{};
    std::array<uint8_t, 48> actual{};
    engine->read(lookup.rdi, output);
    engine->read(dcb + 16, cursor);
    engine->read(base + 8, actual);
    if (std::bit_cast<uint64_t>(output) != base + 8 || std::bit_cast<uint64_t>(cursor) != base + 56 ||
        actual != payload) throw std::runtime_error("wrong primitive update reservation");

    auto copy = lookup;
    copy.rbp = sp + 0x68;
    copy.rdi = base + 64;
    copy.rsi = base + 8;
    copy.rdx = 48;
    put(40, base + 56);
    put(48, copy.rdi);
    put(0xb0, dcb);
    put(0xb8, dcb);
    put(0x158, bias);
    put(0x160, bias);
    put(0x410, base + 112);
    engine->write(base + 56, std::bit_cast<std::array<uint8_t, 8>>(std::array{0xc00c7600u, 0x8cu}));
    auto allowed = [&] {
        return runtime::valid_primitive_copy(*engine, copy, bias, bias, dcb, base, base + 56);
    };
    if (!allowed()) throw std::runtime_error("primitive payload copy rejected");
    for (auto member : {&cpu::Registers::rsp, &cpu::Registers::rbp, &cpu::Registers::rdi,
                        &cpu::Registers::rsi, &cpu::Registers::rdx}) {
        ++(copy.*member);
        if (allowed()) throw std::runtime_error("mutated primitive payload copy accepted");
        --(copy.*member);
    }
    for (auto address : {base, base + 4, base + 56, base + 60, sp + 40, sp + 48, sp + 0xb0,
                         sp + 0xb8, sp + 0x158, sp + 0x160, dcb + 16}) {
        std::array<uint8_t, 1> original{};
        engine->read(address, original);
        engine->write(address, std::array{uint8_t(original[0] ^ 1)});
        if (allowed()) throw std::runtime_error("changed primitive packet accepted");
        engine->write(address, original);
    }

    // After the restored surface, the same helper has a new outer
    // return and its caller reuses one saved DCB slot.
    put(0x110, bias + 0x2623d6);
    put(0xb0, bias + 0x1c839);
    auto following = [&] {
        return runtime::valid_primitive_copy(*engine, copy, bias, bias, dcb, base, base + 56, true);
    };
    if (!runtime::valid_primitive_frame(*engine, sp, bias, true) || !following() || valid() || allowed())
        throw std::runtime_error("following primitive frame rejected");
    for (auto address : {sp + 0xb0, sp + 0xb8, sp + 0x110, sp + 0x158, sp + 0x160}) {
        std::array<uint8_t, 1> original{};
        engine->read(address, original);
        engine->write(address, std::array{uint8_t(original[0] ^ 1)});
        if (following()) throw std::runtime_error("changed following primitive owner accepted");
        engine->write(address, original);
    }
    // A second update advances both packet pointers. The original
    // header remains valid but can no longer authorize this source.
    put(0x410, base + 168);
    put(0x418, base + 256);
    put(40, base + 112);
    put(48, base + 120);
    copy.rdi = base + 120;
    engine->write(base + 112, std::bit_cast<std::array<uint8_t, 8>>(std::array{0xc00c7600u, 0x8cu}));
    auto latest = [&] {
        return runtime::valid_primitive_copy(*engine, copy, bias, bias, dcb, base + 56, base + 112, true);
    };
    if (latest()) throw std::runtime_error("stale primitive packet reused");
    copy.rsi = base + 64;
    if (!latest()) throw std::runtime_error("previous primitive packet rejected");
    auto restored = [&] {
        return runtime::valid_primitive_copy(*engine, copy, bias, bias, dcb, base + 56, base + 112,
                                             true, false, nullptr, 0x17, false, true);
    };
    if (restored()) throw std::runtime_error("early primitive owner accepted after inputs");
    put(0x110, bias + 0x262c72);
    if (!restored() || latest() || runtime::valid_primitive_frame(*engine, sp, bias, false, true))
        throw std::runtime_error("wrong restored primitive route");
    for (auto offset : {0xb0, 0xb8, 0x110, 0x158, 0x160, 0x180}) {
        std::array<uint8_t, 1> original{};
        engine->read(sp + offset, original);
        engine->write(sp + offset, std::array{uint8_t(original[0] ^ 1)});
        if (restored()) throw std::runtime_error("changed restored primitive owner accepted");
        engine->write(sp + offset, original);
    }
    // A completed surface synchronization pins the next reservation.
    // A rewind still leaves enough writable room to overwrite the draw.
    constexpr std::array<uint32_t, 3> draw{0xc0012d00, 6, 2};
    engine->write(base, std::bit_cast<std::array<uint8_t, sizeof(draw)>>(draw));
    put(0x418, base + 256);
    put(0x410, base);
    try {
        runtime::agc_primitive_reserve(*engine, reserve, base + 112);
    } catch (const std::runtime_error& error) {
        if (std::string_view(error.what()) != "changed_primitive_cursor") throw;
        std::array<uint8_t, sizeof(draw)> checked{};
        engine->read(base, checked);
        engine->read(dcb + 16, cursor);
        if (std::bit_cast<std::array<uint32_t, 3>>(checked) != draw || std::bit_cast<uint64_t>(cursor) != base)
            throw std::runtime_error("rejected reservation changed draw or cursor");
        return;
    }
    throw std::runtime_error("rewound primitive reservation accepted");
}
