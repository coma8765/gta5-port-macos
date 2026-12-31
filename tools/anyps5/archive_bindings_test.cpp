#include "archive_bindings.hpp"
#include "gpu/image_view.hpp"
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

// A generated buffer with two records. The last word in the second
// record is valid. Never borrow a trailing word from adjacent memory.
static void indexed_loads() {
    const std::array<Word,8> data{1,2,3,4,5,6,7,8};
    const std::span bytes{reinterpret_cast<const uint8_t*>(data.data()),sizeof(data)};
    const Snapshot memory[]{{0x8000,bytes}};
    std::array<Word,4> words{0x8000,16u<<16,2,0x4dfac};
    IndexedBuffer request{{-1,0},16,4};
    const auto view = indexed_view(request,words,memory);
    require(view.records == 2 && view.stride == 16 && view.bytes.size() == 32);
    require(view.bytes[(view.records-1)*view.stride+12] == 8);
    auto reject = [&](std::string_view why, std::span<const Snapshot> snapshots) {
        try { (void)indexed_view(request,words,snapshots); }
        catch (const Error& e) { require(e.reason == why); return; }
        throw std::runtime_error("accepted invalid indexed view");
    };
    request.extent += 4;
    reject("buffer_bounds",memory);
    request.extent -= 4;
    for (auto lanes : {2u,3u}) {
        request.formatted_words = lanes;
        request.extent = 4*lanes;
        require(indexed_view(request,words,memory).records == 2);
        words[3] = 0x14204;
        reject("unsupported_buffer_control",memory);
        words[3] = 0x4dfac;
        request.formatted_offset = 4;
        reject("buffer_bounds",memory); // requested lanes fit but full float4 crosses the stride
        request.formatted_offset = 0;
    }
    request.extent = 16;
    request.formatted_words = 4;
    words[3] = 0x14204; // a single UINT cannot supply formatted XYZW
    reject("unsupported_buffer_control",memory);
    request.formatted_words = 1;
    require(indexed_view(request,words,memory).records == 2);
    words[3] = 0x4dfac;
    request.formatted_offset = 4;
    reject("buffer_bounds",memory);
    request.formatted_offset = 0;
    request.formatted_words = 0;
    reject("missing_range",{});
    const Snapshot overlap[]{memory[0],{0x801c,bytes.last(4)}};
    reject("overlapping_snapshot",overlap);
    words[2] = 3;
    reject("missing_range",memory);
    words[2] = UINT32_MAX;
    reject("buffer_bounds",memory);
    words[2] = 2;
    words[1] |= 0x80000000;
    reject("invalid_indexed_buffer",memory);
}

static void image_loads() {
    // Single-level 2x2 RGBA8, each row padded to 64 texels.
    std::array<uint8_t,512> data{};
    data[3] = 10; data[7] = 20; data[259] = 30; data[263] = 40;
    const Snapshot memory[]{{0x8000,data}};
    std::array<Word,8> image{0x80,0x43800000,0x80004000,0x90000fac,63};
    auto view = resolve_image_load(image,memory);
    require(view.width == 2 && view.height == 2 && view.row_bytes == 256);
    require(view.bytes[view.row_bytes+7] == 40);
    std::array<Word,4> sampler{0x92};
    require(resolve_image(image,sampler,memory).bytes.data() == view.bytes.data());
    sampler[0] ^= 1;
    try {
        (void)resolve_image(image,sampler,memory);
        throw std::runtime_error("accepted unsupported sampler");
    } catch (const Error& e) { require(std::string_view(e.reason) == "unsupported_sampler"); }
    image[3] ^= 1u << 28;
    try {
        (void)resolve_image_load(image,memory);
        throw std::runtime_error("accepted non-2D image");
    } catch (const Error& e) { require(std::string_view(e.reason) == "unsupported_image"); }
}

int main() try {
    image_loads();
    indexed_loads();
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
