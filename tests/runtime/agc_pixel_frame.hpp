#pragma once
#include "runtime/agc_pixel_frame.hpp"
#include "runtime/agc_sampler_profile.hpp"

#include <map>

inline void test_static_sampler() {
    using namespace ps5::runtime;
    constexpr uint64_t sp = 0x710008, bias = 0x800000, owner = 0x52000000;
    constexpr uint64_t dcb = bias + 0x2d74368, input = bias + 0x2d75c2c;
    constexpr NestedSurface surface{sp, bias + 0x261d85, bias + 0x262b4e, bias + 0x2d76134, owner};
    SamplerProfile profile{
        .inputs = {{0x690, 0x2d75c2c, 0x262b7b, 0}, {0x6a0, 0x2d75d9c, 0x262b96, 1},
                   {0x6d0, 0x2d762a4, 0x262bb1, 2},
                   {0x6e8, 0x2d7663c, 0x262bcc, 4}, {0x6d8, 0x2d76134, 0x262be7, 7},
                   {0x698, 0x2d75ce4, 0x262c02, 8}, {0x6c0, 0x2d75fc4, 0x262c1d, 9}},
        .copy_index = 2, .queue = 0x2d74368, .packed_base = 0x2d74300,
        .surface_return = 0x261d85, .parent_return = 0x262b4e, .target = 0x2d76134,
        .target_slot = 0x6d8, .state_slot = 0xd30, .state = 0x2d77320,
        .writer_return = 0x256e3, .reserve_return = 0x1a33c, .acquire_return = 0x1a2f0,
        .sync_return = 0x1a371, .bind_return = 0x35ca, .outer_return = 0x263b32,
        .viewport_count = 11, .vertex_count = 144, .first_vertex = 2544};
    std::map<uint64_t, uint64_t> saved{
        {owner + 0x690, input}, {owner + 0x6d8, surface.target},
        {owner + 0xd30, bias + 0x2d77320},
        {sp + 0x88, sp + 0xc8}, {sp + 0x90, bias + 0x1a2f0},
        {sp + 0xa0, dcb}, {sp + 0xa8, input}, {sp + 0xb8, input},
        {sp + 0xc0, 0}, {sp + 0xf0, bias + 0x2d74300},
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
    auto valid = [&] { return profile.matches(bias, dcb, surface, word); };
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
        if (profile.matches(bias, dcb, other, word))
            throw std::runtime_error("substituted static sampler profile");
    }
    for (auto resume : {0x26279e, 0x2627d6, 0x262aa5}) {
        saved[sp + 0x130] = bias + resume;
        if (valid()) throw std::runtime_error("previous sampler continuation accepted");
    }
    saved[sp + 0x130] = bias + 0x262b7b;
    saved[sp + 0x148] = 11;
    if (!valid() || profile.matches(bias, dcb + 8, surface, word))
        throw std::runtime_error("incorrect static sampler DCB or packed viewport count");
    saved[sp + 0x158] = (10ull << 32) | 2544;
    if (valid()) throw std::runtime_error("stale viewport index accepted");
    saved[sp + 0x158] = (11ull << 32) | 2544;
    // Only the outer global acquire advances the expected index. A
    // repeated first frame and a premature second frame must both fail.
    const auto first_frame = saved;
    constexpr uint64_t second = bias + 0x2d75d9c;
    auto next = [&] { return profile.matches(bias, dcb, surface, word, 1); };
    if (next()) throw std::runtime_error("first static sampler accepted twice");
    saved[owner + 0x6a0] = second;
    saved[sp + 0x98] = input + 4;
    for (auto address : {sp + 0xa8, sp + 0xb8, sp + 0xe8, sp + 0x110})
        saved[address] = second;
    if (valid() || next()) throw std::runtime_error("input change advanced static sampler");
    saved[sp + 0x130] = bias + 0x262b96;
    if (valid() || next()) throw std::runtime_error("unpacked sampler index accepted");
    saved[sp + 0xc0] = 1ull << 32;
    saved[sp + 0xf0] = (1ull << 32) | (bias + 0x2d74300);
    saved[sp + 0x118] = (1ull << 32) | owner;
    if (valid() || !next()) throw std::runtime_error("incorrect second sampler frame");

    // Swapping just one packed argument with the earlier invocation
    // must fail even when the rest of the frame identifies input two.
    for (auto offset : {0xc0, 0xf0, 0x118}) {
        auto& field = saved[sp + offset];
        const auto original = field;
        field = first_frame.at(sp + offset);
        if (next()) throw std::runtime_error("stale packed static sampler index");
        field = (2ull << 32) | uint32_t(original);
        if (next()) throw std::runtime_error("future packed static sampler index");
        field = original;
    }
    for (auto& [address, value] : saved) {
        ++value;
        if (next()) throw std::runtime_error("changed second sampler caller accepted");
        --value;
    }
    saved[sp + 0x130] = bias + 0x262b7b;
    if (next()) throw std::runtime_error("first return reused on second sampler");
    saved[sp + 0x130] = bias + 0x262b96;
    saved[sp + 0x98] = second + 4;
    if (next()) throw std::runtime_error("second sampler lost prior input");
    saved[sp + 0x98] = input + 4;
    saved[owner + 0x690] = second;
    if (next()) throw std::runtime_error("first sampler slot changed after acquire");
    saved[owner + 0x690] = input;
    if (!next()) throw std::runtime_error("failed checks consumed the second sampler");
    auto third_sampler = [&] { return profile.matches(bias, dcb, surface, word, 2); };
    auto prior_only = [&](uint64_t address) {
        if (address == owner + 0x6d0)
            throw std::runtime_error("second sampler read future input");
        return word(address);
    };
    if (third_sampler() || !profile.matches(bias, dcb, surface, prior_only, 1))
        throw std::runtime_error("incorrect input prefix at second sampler");

    constexpr uint64_t third = bias + 0x2d762a4;
    const auto second_frame = saved;
    saved[owner + 0x6d0] = third;
    saved[sp + 0x98] = second + 4;
    for (auto offset : {0xa8, 0xb8, 0xe8, 0x110}) saved[sp + offset] = third;
    saved[sp + 0x130] = bias + 0x262bb1;
    if (valid() || next() || third_sampler())
        throw std::runtime_error("third input accepted before index advance");
    saved[sp + 0xc0] = 2ull << 32;
    saved[sp + 0xf0] = (2ull << 32) | (bias + 0x2d74300);
    saved[sp + 0x118] = (2ull << 32) | owner;
    if (valid() || next() || !third_sampler())
        throw std::runtime_error("incorrect third static sampler frame");
    const auto third_frame = saved;
    auto writer = [&] { return profile.matches(bias, dcb, surface, word, 2, true); };
    if (writer()) throw std::runtime_error("sampler acquire reused for pixel writer");
    saved[sp + 0x48] = sp + 0x88;
    saved[sp + 0x50] = bias + 0x256e3;
    saved[sp + 0x90] = bias + 0x1a33c;
    if (writer() || third_sampler()) throw std::runtime_error("stale second input in writer");
    saved[sp + 0x98] = third + 4;
    if (!writer() || third_sampler()) throw std::runtime_error("wrong third input writer");
    for (auto& [address, value] : saved) {
        ++value;
        if (writer()) throw std::runtime_error("changed third input writer frame");
        --value;
    }
    for (auto previous : {input + 4, second + 4, third, surface.target + 4}) {
        saved[sp + 0x98] = previous;
        if (writer()) throw std::runtime_error("changed writer descriptor");
    }
    saved[sp + 0x98] = third + 4;
    for (unsigned index : {0u, 1u, 3u}) {
        if (profile.matches(bias, dcb, surface, word, index, true))
            throw std::runtime_error("unexpected writer index");
    }
    // The payload lookup repurposes the innermost reserve frame.
    // The writer and the outer callers must still be intact.
    saved[sp] = bias + 0x247a0;
    saved[sp + 8] = 0x12345678;
    if (!writer()) throw std::runtime_error("payload lookup rejected");
    saved = third_frame;
    for (auto& [address, value] : saved) {
        ++value;
        if (third_sampler()) throw std::runtime_error("changed third sampler caller accepted");
        --value;
    }
    for (const auto& prior : {first_frame, second_frame}) {
        // Even a single stale packed index is enough to reject the frame.
        for (auto offset : {0xc0, 0xf0, 0x118, 0x130, 0xa8, 0xb8, 0xe8, 0x110}) {
            saved[sp + offset] = prior.at(sp + offset);
            if (third_sampler()) throw std::runtime_error("stale third sampler argument");
            saved[sp + offset] = third_frame.at(sp + offset);
        }
    }
    for (auto previous : {input + 4, second, third + 4, surface.target + 4}) {
        saved[sp + 0x98] = previous;
        if (third_sampler()) throw std::runtime_error("wrong prior sampler view");
    }
    saved[sp + 0x98] = second + 4;
    for (auto offset : {0x690, 0x6a0, 0x6d8}) {
        std::swap(saved[owner + offset], saved[owner + 0x6d0]);
        if (third_sampler()) throw std::runtime_error("crossed sampler binding slots");
        std::swap(saved[owner + offset], saved[owner + 0x6d0]);
    }
    // A coherent replacement of the current input cannot stand in for
    // the expected target, even if the owner and all frame copies agree.
    for (auto replacement : {input, second, surface.target}) {
        saved[owner + 0x6d0] = replacement;
        for (auto offset : {0xa8, 0xb8, 0xe8, 0x110}) saved[sp + offset] = replacement;
        if (third_sampler()) throw std::runtime_error("substituted third sampler input");
    }
    // Once all slots are populated, older inputs remain readable. The
    // live frame must still identify exactly one step of the sequence.
    const std::array frames{&first_frame, &second_frame, &third_frame};
    for (unsigned current = 0; current < frames.size(); ++current) {
        saved = *frames[current];
        saved[owner + 0x6a0] = second;
        saved[owner + 0x6d0] = third;
        for (unsigned expected = 0; expected < frames.size(); ++expected) {
            if (profile.matches(bias, dcb, surface, word, expected) != (current == expected))
                throw std::runtime_error("static sampler progression lost caller identity");
        }
    }

    saved = third_frame;
    for (unsigned i = 3; i < profile.inputs.size(); ++i) {
        const auto& binding = profile.inputs[i];
        const uint64_t packed = uint64_t(binding.sampler) << 32;
        saved[owner + binding.slot] = bias + binding.target;
        saved[sp + 0x98] = bias + profile.inputs[i - 1].target + 4;
        for (auto offset : {0xa8, 0xb8, 0xe8, 0x110}) saved[sp + offset] = bias + binding.target;
        saved[sp + 0x130] = bias + binding.resume;
        saved[sp + 0xc0] = packed;
        saved[sp + 0xf0] = packed | (bias + profile.packed_base);
        saved[sp + 0x118] = packed | owner;
        if (!profile.matches(bias, dcb, surface, word, i) ||
            profile.matches(bias, dcb, surface, word, i - 1) ||
            profile.matches(bias, dcb, surface, word, i, true))
            throw std::runtime_error("wrong sparse sampler binding");
        for (auto& [address, value] : saved) {
            ++value;
            if (profile.matches(bias, dcb, surface, word, i))
                throw std::runtime_error("changed retained sampler frame");
            --value;
        }
    }

    auto no_read = [](uint64_t) -> uint64_t {
        throw std::runtime_error("unsupported static sampler read");
    };
    for (unsigned invalid : {7u, 8u, UINT32_MAX}) {
        if (profile.matches(bias, dcb, surface, no_read, invalid))
            throw std::runtime_error("unsupported static sampler index");
    }
    auto alias = surface;
    alias.storage |= 1ull << 32;
    if (profile.matches(bias, dcb, alias, no_read, 1))
        throw std::runtime_error("wide owner aliased packed sampler index");
    constexpr uint64_t wide_bias = (1ull << 32) + bias;
    alias = surface;
    alias.target += 1ull << 32;
    alias.parent_resume += 1ull << 32;
    alias.resume += 1ull << 32;
    if (profile.matches(wide_bias, dcb + (1ull << 32), alias, no_read, 1))
        throw std::runtime_error("wide address overlapped packed sampler argument");
    saved = first_frame;
    // Neither index zero nor its validator should consume the next input.
    auto only_first = [&](uint64_t address) {
        if (address == owner + 0x6a0 || address == owner + 0x6d0 || address == sp + 0x98)
            throw std::runtime_error("first sampler read second-only input");
        return word(address);
    };
    if (!profile.matches(bias, dcb, surface, only_first, 0))
        throw std::runtime_error("explicit first static sampler rejected");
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
    if (profile.matches(bias, dcb, bad, unreadable)) throw std::runtime_error("wrapped static frame");
    bad = surface;
    bad.storage = UINT64_MAX - 0xd36;
    if (profile.matches(bias, dcb, bad, unreadable) ||
        profile.matches(UINT64_MAX - 0x2d7731f, dcb, surface, unreadable) ||
        profile.matches(0, dcb, surface, unreadable))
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
    const runtime::PixelWriterSite site{30, 0x1430, 0x1920};
    auto profiled = [&] (uint64_t expected) {
        return runtime::valid_pixel_frame(*engine, sp, bias, expected, &site);
    };
    if (profiled(0)) throw std::runtime_error("legacy writer accepted for profiled site");
    store(0x70, bias + site.inner);
    store(0xb0, bias + site.outer);
    if (!profiled(0) || !profiled(bias + site.outer) || profiled(bias + outer[0]) || valid())
        throw std::runtime_error("profiled pixel writer mismatch");
    store(0x70, bias + inner[2]);
    if (profiled(0)) throw std::runtime_error("changed inner writer accepted");
    store(0xb0, bias + outer[2]);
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
