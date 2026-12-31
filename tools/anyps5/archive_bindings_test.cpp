#include "archive_bindings.hpp"
#include "archive_sample_view_test.hpp"
#include <array>
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace archive_graphics;
using namespace ps5::gpu;

static void require(bool ok) {
    if (!ok) throw std::runtime_error("unexpected scalar binding");
}

// Trace a pointer table -> nested table -> float4 V# -> two words.
// Supply only the exact active ranges, including a nonzero descriptor word.
static void indirect_loads() {
    ScalarMemory sm(8);
    std::vector<Read> reads;
    std::string args;
    auto unsupported = [](auto op) {
        try { op(); }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("accepted invalid scalar flow");
    };
    sm.load(reads, args, false, 8, 12, 2, 16);
    unsupported([&]{ sm.read(12); });
    unsupported([&]{ sm.invalidate(13); });
    unsupported([&]{ sm.load(reads, args, false, 12, 20, 8, 48); });
    sm.wait();
    sm.load(reads, args, false, 12, 20, 8, 48);
    sm.wait();
    const auto image = sm.reference(20,8);
    const auto sampler = sm.reference(24,4);
    sm.load(reads, args, true, 24, 106, 2, 32);
    sm.wait();
    require(sm.read(107) == "b2[1]" && reads[2].parent_word == 4);
    sm.invalidate(25);
    unsupported([&]{ sm.load(reads, args, true, 24, 106, 2, 32); });
    require(!sm.direct(24,4) && sm.direct(8,2));
    const Word users[]{0x1000, 0x12};
    const Word table[]{0x2000, 0x12};
    const Word descriptors[]{0,0,0,0, 0x3000, 0x100012, 3, 0x4dfac};
    const uint8_t constants[]{0,1,2,3,4,5,6,7};
    const Snapshot memory[]{
        {0x1200001010, {reinterpret_cast<const uint8_t*>(table), sizeof(table)}},
        {0x1200002030, {reinterpret_cast<const uint8_t*>(descriptors), sizeof(descriptors)}},
        {0x1200003020, constants}};
    const auto result = archive_graphics::bind(reads, users, memory);
    require(result.size() == 3 && result[2].data.data() == constants && result[2].data.size() == 8);
    auto tex = descriptor<8>(image, reads, result, users);
    auto state = descriptor<4>(sampler, reads, result, users);
    require(std::ranges::equal(tex, descriptors) && std::ranges::equal(state, std::span(descriptors).last(4)));
    require(descriptor<4>(sm.reference(8,4), reads, result, descriptors)[3] == 0);
    unsupported([&]{ sm.reference(20,8); }); // overwritten component
    try {
        (void)descriptor<8>(sampler, reads, result, users);
        throw std::runtime_error("accepted descriptor across a load boundary");
    } catch (const Error& e) {
        require(std::string_view(e.reason) == "invalid_graphics_descriptor");
    }
    auto rejects = [&](std::string_view reason) {
        try { (void)archive_graphics::bind(reads, users, memory); }
        catch (const Error& e) { require(e.reason == reason); return; }
        throw std::runtime_error("accepted invalid indirect binding");
    };
    reads[2].offset = 48;
    rejects("buffer_bounds");
    reads[2].offset = 0;
    rejects("missing_range");
    reads[2].parent_word = UINT32_MAX;
    rejects("invalid_scalar_parent");
    reads[2].parent_word = 4;
    reads[2].parent = 2;
    rejects("invalid_scalar_parent");
}

int main() try {
    check_pixel_bindings();
    indirect_loads();
    constexpr Address base = 0x1200001000;
    constexpr std::array<Word, 8> users{0x1000, 0x100012, 8, 0x4dfac,
                                       0x1040, 0x100012, 4, 0x4dfac};
    std::array<uint8_t, 132> data{};
    std::array memory{Snapshot{base-4, data}};
    require(archive_graphics::bind({}, {}, {}).empty());
    const Read reads[]{{4, 0, 64}, {0, 12, 16}, {0, 4, 4}, {0, 8, 8}, {4, 0, 32}};
    const auto bound = archive_graphics::bind(reads, users, memory);
    require(bound.size() == 2);
    require(bound[0].slot == 0 && bound[0].data.data() == data.data()+4 && bound[0].data.size() == 28);
    require(bound[1].slot == 4 && bound[1].data.data() == data.data()+68 && bound[1].data.size() == 64);
    auto rejects = [](Read read, std::span<const Word> u, std::span<const Snapshot> m, std::string_view why) {
        try {
            (void)archive_graphics::bind({&read, 1}, u, m);
        } catch (const Error& e) {
            require(e.reason == why);
            return;
        }
        throw std::runtime_error("accepted invalid binding");
    };
    rejects({UINT32_MAX-1,0,4}, users, memory, "invalid_scalar_descriptor_slot");
    const Word null_ptr[]{0,0};
    const Word high_ptr[]{0,0x10000};
    rejects({0,0,4,true}, null_ptr, memory, "invalid_scalar_pointer");
    rejects({0,0,4,true}, high_ptr, memory, "buffer_overflow");
    const Read collision[]{{0,0,4},{4,0,4,false,-1,0,0}};
    try {
        (void)archive_graphics::bind(collision, users, memory);
        throw std::runtime_error("accepted overlapping Metal slots");
    } catch (const Error& e) {
        require(std::string_view(e.reason) == "scalar_slot_conflict");
    }
    rejects({1,0,4}, users, memory, "invalid_scalar_descriptor_slot");
    rejects({4,0,4}, std::span(users).first(7), memory, "invalid_scalar_descriptor_slot");
    rejects({0,0,12}, users, memory, "invalid_scalar_load_width");
    rejects({0,3,4}, users, memory, "unaligned_buffer");
    rejects({0,UINT32_MAX-3,4}, users, memory, "buffer_bounds");
    rejects({4,60,8}, users, memory, "buffer_bounds");
    auto bad = users;
    bad[3] ^= 1;
    rejects({0,0,4}, bad, memory, "unsupported_buffer_control");
    bad = users;
    bad[1] |= 0x80000000;
    rejects({0,0,4}, bad, memory, "unsupported_buffer_stride");
    bad[0] = 0xfffffffc;
    bad[1] = 0x10ffff;
    rejects({0,0,4}, bad, memory, "buffer_overflow");
    std::array partial{Snapshot{base+4, std::span(data).first(4)}};
    rejects({0,4,4}, users, partial, "missing_range");
    std::array overlap{partial[0], memory[0]};
    rejects({0,4,4}, users, overlap, "overlapping_snapshot");
    return 0;
} catch (const Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
}
