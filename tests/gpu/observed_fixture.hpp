#pragma once
#include "batch_shaders.hpp"
#include "gpu/submission.hpp"

#include <bit>
#include <cstring>

// Synthetic PS5S. The four surfaces have no initial snapshots. Their only
// source of pixels is the fill dispatches and the three dependent draws.
inline ps5::gpu::SubmissionCapture observed_fixture(bool unbound_final = false,
                                                     uint32_t final_mask = 15,
                                                     uint32_t shader_mask = 15) {
    using namespace ps5::gpu;
    using Words = std::vector<Word>;
    static_assert(std::endian::native == std::endian::little);
    SubmissionCapture c{Origin::generated, 1, 1, 0x4000,
                        {0x100000000, {0xc0001200, 9, 0xc004105c, 1, 0, 1, 0, 0}}, {}, {}, {}};
    auto append = [&](std::initializer_list<Word> data) {
        auto& words = c.commands.words;
        words.insert(words.end(), data);
    };
    auto store = [&](Address base, const Words& words) {
        Resource r{base, std::vector<uint8_t>(words.size() * sizeof(Word))};
        std::memcpy(r.bytes.data(), words.data(), r.bytes.size());
        c.resources.push_back(std::move(r));
    };
    auto program = [&](Address pc, Word stage, Word lo, Word header_size, Word size,
                       std::span<const Word> code) {
        const Address header = pc + 65536;
        Words metadata(header_size / 4);
        auto pointer = [&](Word index, Address address) {
            metadata[index] = Word(address);
            metadata[index + 1] = Word(address >> 32);
        };
        metadata[0] = 0x34333231;
        metadata[1] = 0x18;
        pointer(2, header + 96);
        pointer(4, pc);
        pointer(8, header + 152);
        metadata[16] = header_size;
        metadata[17] = size;
        metadata[22] = stage << 16;
        metadata[23] = 2;
        metadata[38] = lo;
        metadata[39] = Word(pc >> 8);
        metadata[40] = lo + 1;
        metadata[41] = Word(pc >> 40);
        store(header, metadata);
        Words allocation(code.begin(), code.end());
        allocation.resize(size / 4);
        store(pc, allocation);
    };
    constexpr Address kernel = 0x300000000, vertex = 0x300020000;
    constexpr Address modulation = 0x300040000, masked = 0x300060000;
    program(kernel, 0, 0x20c, 304, 240, batch_shaders::fill);
    program(vertex, 2, 0xc8, 376, 800, batch_shaders::vertex);
    program(modulation, 1, 8, 368, 400, batch_shaders::modulation);
    program(masked, 1, 8, 368, 400, batch_shaders::mask);

    constexpr Address surfaces[]{0x200000000, 0x200100000, 0x200200000, 0x200300000};
    constexpr Word records = 3 * 2 * 65536 / 16; // 320x180 in padded 128x128 tiles
    for (const Address at : surfaces) {
        const Word value = at == surfaces[0] ? 0xff0000ff : (at == surfaces[3] ? 0xffff0000 : 0);
        append({0xc0037600, 0x207, 64, 1, 1,
                0xc0027600, 0x20c, Word(kernel >> 8), Word(kernel >> 40),
                0xc0027600, 0x212, 0x402c0041, 0x90,
                0xc0087600, 0x240, Word(at), Word(at >> 32) | 0x100000, records, 0x4bfac,
                value, value, value, value, 0xc0031500, records, 1, 1, 0x61});
    }

    auto fp = [](float f) { return std::bit_cast<Word>(f); };
    auto quad = [&](Words& data, float l, float t, float r, float b) {
        auto point = [&](float x, float y) {
            data.insert(data.end(), {fp(x), fp(y), fp(x), fp(y), 0xffffffff, 0, 0, 0});
        };
        point(l,t); point(r,t); point(l,b);
        point(r,t); point(r,b); point(l,b);
    };
    Words initial, stream;
    quad(initial, 0, 0, 320, 180);
    for (int y : {0, 90})
        for (int x : {0, 160}) quad(stream, x, y, x + 160, y + 90);
    quad(stream, 0, 0, 160, 180);
    quad(stream, 160, 0, 320, 180);
    // Only the first 36 records of the streaming allocation are fetched.
    store(0x1000000, initial);
    store(0x2000000, stream);
    store(0x10000, {0x1000000, 0x200000, 6, 0x4dfac, 0x1000010, 0x200000, 6, 0x38fac});
    store(0x11000, {0x2000000, 0x200000, 76800, 0x4dfac, 0x2000010, 0x200000, 76800, 0x38fac});
    store(0x12000, {0, 1});
    store(0x13000, {fp(320), fp(180)});
    store(0x14000, {320, 180});
    store(0x15570, {fp(0)});
    store(0x16000, {fp(0.125f), fp(1)});

    auto barrier = [&] {
        // Align the label inside the NOP payload after the surface events.
        const Address at = c.commands.address + c.commands.words.size() * sizeof(Word);
        const Address label = (at + 16 + 11) & ~Address{7};
        const Word lo = Word(label), hi = Word(label >> 32);
        append({0xc0004600, 0x410, 0xc0004600, 46, 0xc0081000, 0,0,0,0,0,0,0,0,0,
                0xc0033700, 0x100200, lo, hi, 0,
                0xc0064900, 0x52d, 0x20010000, lo, hi, 1, 0, 0,
                0xc0027904, 0x342, 0xc8010000 | hi, lo,
                0xc0053c00, 0x13, lo, hi, 1, 0xffffffff, 0x19,
                0xc0017904, 0x342, 0xc8000000,
                0xc0065800, 0x80000000, ((lo & 255) + 287) / 256, 0,
                Word(label >> 8), Word(label >> 40), 0x19, 0x9000,
                0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x320});
    };
    Word next = 0x30000;
    auto table = [&](Word packet, const Words& pairs) {
        store(next, pairs);
        append({packet, next, 0, 0x80000000, Word(pairs.size() / 2)});
        next += 0x1000;
    };
    constexpr Word counts[]{6, 24, 12};
    for (Word i = 0; i < 3; ++i) {
        barrier();
        const Address source = surfaces[i], target = surfaces[i + 1];
        const Address pixel = i ? masked : modulation;
        Words sh{0xc8, Word(vertex >> 8), 0xc9, Word(vertex >> 40),
                 8, Word(pixel >> 8), 9, Word(pixel >> 40),
                 0x8c, 0x13000, 0x8d, 0x100000, 0x8e, 1, 0x8f, 0x4dfac,
                 0x90, 0x14000, 0x91, 0x100000, 0x92, 1, 0x93, 0x4dfac,
                 0x94, i ? 0x11000u : 0x10000u, 0x95, 0, 0x96, 0x12000, 0x97, 0,
                 0xc, Word(source >> 8), 0xd, Word(source >> 40) | 0xc3800000,
                 0xe, (179 << 14) | (319 >> 2), 0xf, 0x91b00fac,
                 0x10, 0, 0x11, 0x700000, 0x12, 0, 0x13, 0,
                 0x14, 0x92, 0x15, 0xfff000, 0x16, 0x05000000, 0x17, 0};
        if (!i) sh.insert(sh.end(), {
            0x18, 0x15000, 0x19, 0x100000, 0x1a, 91, 0x1b, 0x4dfac,
            0x1c, 0x16000, 0x1d, 0x100000, 0x1e, 1, 0x1f, 0x4dfac});
        if (unbound_final && i == 2) {
            for (std::size_t j = 0; j < sh.size(); j += 2)
                if (sh[j] >= 0xc && sh[j] < 0x14) sh[j + 1] = 0;
        }
        table(0xc0036300, sh);
        table(0xc0039f00, {
            0x318, Word(target >> 8), 0x390, Word(target >> 40),
            0x3b0, (319 << 14) | 179, 0x31b, 0, 0x31c, 0x8028,
            0x31d, 0, 0x31e, 0x48, 0x3b8, 0x4dc6c000,
            0x10f, fp(160), 0x110, fp(160), 0x111, fp(-90), 0x112, fp(90),
            0x113, fp(1), 0x114, 0, 0x80, 0, 0x94, 0, 0x95, 0xb40140,
            0x8e, i == 2 ? final_mask : 15u, 0x8f, shader_mask,
            0x1e0, i == 2 ? 0x21010101u : 0x61610504u,
            0x191, i ? 0u : 1u, 0x192, 1, 0x1b6, i ? 2u : 1u});
        table(0xc0036400, {0x242, 4, vertex_base_register - 0xc000, i == 2 ? 24u : 0u});
        append({0xc0012d00, counts[i], 2});
    }
    return c;
}
