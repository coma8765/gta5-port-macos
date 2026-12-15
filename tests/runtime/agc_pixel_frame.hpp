#pragma once
#include "runtime/agc_pixel_frame.hpp"

#include <map>

inline void test_static_sampler() {
    using namespace ps5::runtime;
    constexpr uint64_t sp = 0x710008, bias = 0x800000, owner = 0x52000000;
    constexpr uint64_t dcb = bias + 0x2d74368, input = bias + 0x2d75c2c;
    constexpr NestedSurface surface{sp, bias + 0x261d85, bias + 0x262b4e, bias + 0x2d76134, owner};
    std::map<uint64_t, uint64_t> saved{
        {owner + 0x690, input}, {owner + 0x6d8, surface.target},
        {owner + 0xd30, bias + 0x2d77320},
        {sp + 0x88, sp + 0xc8}, {sp + 0x90, bias + 0x1a2f0},
        {sp + 0xa0, dcb}, {sp + 0xa8, input}, {sp + 0xb8, input},
        {sp + 0xc8, sp + 0xf8}, {sp + 0xd0, bias + 0x1a371},
        {sp + 0xe8, input}, {sp + 0xf8, sp + 0x128}, {sp + 0x100, bias + 0x35ca},
        {sp + 0x110, input}, {sp + 0x118, owner}, {sp + 0x128, sp + 0x198},
        {sp + 0x130, bias + 0x262b7b}, {sp + 0x148, 0x42b400000000000b},
        {sp + 0x150, 144ull << 32}, {sp + 0x158, (11ull << 32) | 2544},
        {sp + 0x178, owner}, {sp + 0x180, owner}, {sp + 0x198, sp + 0x218},
        {sp + 0x1a0, bias + 0x263b32}};
    auto word = [&](uint64_t address) {
        const auto it = saved.find(address);
        return it == saved.end() ? uint64_t{} : it->second;
    };
    auto valid = [&] { return static_sampler(bias, dcb, surface, word); };
    if (!valid()) throw std::runtime_error("static sampler rejected");
    for (auto& [address, value] : saved) {
        ++value;
        if (valid()) throw std::runtime_error("changed static sampler caller accepted");
        --value;
    }
    for (auto member : {&NestedSurface::sp, &NestedSurface::resume, &NestedSurface::parent_resume,
                        &NestedSurface::storage, &NestedSurface::target}) {
        auto other = surface;
        other.*member += 8;
        if (static_sampler(bias, dcb, other, word))
            throw std::runtime_error("substituted static sampler profile");
    }
    for (auto resume : {0x26279e, 0x2627d6, 0x262aa5}) {
        saved[sp + 0x130] = bias + resume;
        if (valid()) throw std::runtime_error("previous sampler continuation accepted");
    }
    saved[sp + 0x130] = bias + 0x262b7b;
    saved[sp + 0x148] = 11;
    if (!valid() || static_sampler(bias, dcb + 8, surface, word))
        throw std::runtime_error("incorrect static sampler DCB or packed viewport count");
    saved[sp + 0x158] = (10ull << 32) | 2544;
    if (valid()) throw std::runtime_error("stale viewport index accepted");
    saved[sp + 0x158] = (11ull << 32) | 2544;
    // Scratch construction can change the entire inner frame. The
    // outer frame at +0x88 and its caller remain in place.
    for (uint64_t address = sp - 0x500; address < sp + 0x88; address += 8)
        saved[address] = 0xdeadbeef;
    if (!valid()) throw std::runtime_error("scratch contents affected static sampler");
    for (auto offset : {0x118, 0x178, 0x180}) saved[sp + offset] = owner + 32;
    if (valid()) throw std::runtime_error("detached outer owner accepted");
    for (auto offset : {0x118, 0x178, 0x180}) saved[sp + offset] = owner;
    // Matching copies in every frame cannot authorize a substituted input.
    for (auto address : {sp + 0xa8, sp + 0xb8, sp + 0xe8, sp + 0x110, owner + 0x690})
        saved[address] = surface.target;
    if (valid()) throw std::runtime_error("active target substituted for sampled input");

    auto unreadable = [](uint64_t) -> uint64_t {
        throw std::runtime_error("invalid static sampler read");
    };
    auto bad = surface;
    bad.sp = UINT64_MAX - 0x217;
    if (static_sampler(bias, dcb, bad, unreadable)) throw std::runtime_error("wrapped static frame");
    bad = surface;
    bad.storage = UINT64_MAX - 0xd36;
    if (static_sampler(bias, dcb, bad, unreadable) ||
        static_sampler(UINT64_MAX - 0x2d7731f, dcb, surface, unreadable) ||
        static_sampler(0, dcb, surface, unreadable))
        throw std::runtime_error("invalid static sampler owner range");
}

inline void test_agc_pixel_frame() {
    test_static_sampler();
    using namespace ps5;
    constexpr uint64_t stack = 0x100000, sp = stack + 0x108, bias = 0x800000;
    auto engine = cpu::unicorn();
    engine->map(stack, 16384, 6);
    auto store = [&](uint64_t offset, uint64_t word) {
        engine->write(sp + offset, std::bit_cast<std::array<uint8_t, 8>>(word));
    };
    auto valid = [&](uint64_t outer = 0) { return runtime::valid_pixel_frame(*engine, sp, bias, outer); };
    constexpr uint64_t inner[] = {0x25ae3, 0x256e3, 0x255e3};
    constexpr uint64_t outer[] = {0x1d434, 0x1d46d, 0x1d4a3};
    store(0x68, sp + 0xa8);
    store(0xa8, sp + 0xf8);
    store(0xf8, sp + 0x128);
    store(0x100, bias + 0x261637);
    for (size_t i = 0; i < 3; ++i) {
        store(0x70, bias + inner[i]);
        for (size_t j = 0; j < 3; ++j) {
            store(0xb0, bias + outer[j]);
            if (runtime::valid_pixel_writer(*engine, sp, bias, 16) != (i == 0 && j == 0) ||
                runtime::valid_pixel_writer(*engine, sp, bias, 28) != (i == 1 && j == 1) ||
                runtime::valid_pixel_writer(*engine, sp, bias, 20))
                throw std::runtime_error("wrong writer for selected pixel packet");
            if (valid() != (i == j) || valid(bias + outer[i]) != (i == j) ||
                valid(bias + outer[(i + 1) % 3]))
                throw std::runtime_error("pixel resource caller mismatch");
        }
    }
    for (auto offset : {0x68, 0xa8, 0xf8, 0x100}) {
        std::array<uint8_t, 8> saved{};
        engine->read(sp + offset, saved);
        store(offset, 0);
        if (valid()) throw std::runtime_error("changed pixel resource frame accepted");
        engine->write(sp + offset, saved);
    }
    if (runtime::valid_pixel_frame(*engine, stack + 16384 - 0x100, bias) ||
        runtime::valid_pixel_frame(*engine, UINT64_MAX - 7, bias) ||
        runtime::valid_pixel_frame(*engine, sp, UINT64_MAX))
        throw std::runtime_error("invalid pixel resource frame range accepted");
}
