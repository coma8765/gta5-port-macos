#include "gpu/image_view.hpp"

#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;
static void check(bool ok) {
    if (!ok) throw std::runtime_error("incorrect image view");
}

static void reject(auto operation, std::string_view reason) {
    try { operation(); }
    catch (const Error& e) { check(reason == e.reason); return; }
    throw std::runtime_error("invalid image accepted");
}

static void test_single_level_samplers() {
    constexpr Address base = 0x820000;
    std::array<uint8_t, 64*64*4> rgba{};
    Snapshot resources[]{{base, rgba}};
    std::array<Word, 8> image{Word(base >> 8), 0xc3800000, 0x800fc00f, 0x90000fac};
    constexpr std::array<Word, 4> fixed{0x92, 0, 0, 0};
    constexpr std::array<Word, 4> ranged{0x92, 0x00fff000, 0x05000000, 0};
    for (auto sampler : {fixed, ranged}) {
        auto read = [&]{ return resolve_image(image, sampler, resources); };
        const auto view = read();
        check(view.address == base && view.width == 64 && view.height == 64 &&
              view.row_bytes == 256 && view.bytes.data() == rgba.data() &&
              view.bytes.size() == rgba.size());

        // Reject every single-bit change, including CLAMP_X/Y/Z, LOD
        // bounds and bias, both XY filters, Z, mip and border options.
        for (auto& word : sampler) {
            for (Word bit = 1; bit; bit <<= 1) {
                word ^= bit;
                reject(read, "unsupported_sampler");
                word ^= bit;
            }
        }
        reject([&]{ resolve_image(image, std::span(sampler).first(3), resources); },
               "unsupported_sampler");
        std::array<Word, 5> extended{};
        std::ranges::copy(sampler, extended.begin());
        reject([&]{ resolve_image(image, extended, resources); }, "unsupported_sampler");

        // The sampler is never evidence of a valid texture. Keep linear,
        // single-level, 2D constraints even with the wider sampler LOD range.
        reject([&]{ resolve_image({}, sampler, resources); }, "invalid_image_descriptor");
        reject([&]{ resolve_image(std::array<Word, 8>{}, sampler, resources); }, "unsupported_image");
        reject([&]{ resolve_image(image, sampler, {}); }, "missing_range");
        for (auto bit : {12, 16, 20, 24, 28}) { // base, last, tiling, dimensionality
            image[3] ^= 1u << bit;
            reject(read, "unsupported_image");
            image[3] ^= 1u << bit;
        }
        image[5] = 1u << 4; // MAX_MIP
        reject(read, "unsupported_image");
        image[5] = 0;
    }
    // Do not mix the LOD and filter words from different profiles.
    for (auto hybrid : {fixed, ranged}) {
        hybrid[1] ^= ranged[1];
        reject([&]{ resolve_image(image, hybrid, resources); }, "unsupported_sampler");
    }
}

int main() {
    test_single_level_samplers();
    constexpr Address base = 0x123456789000;
    std::array<uint8_t, 1024> storage{};
    Snapshot snapshots[]{{base, storage}};
    // 5 x 3 with an explicit pitch of 64 texels, 256 bytes into the snapshot.
    Word image[]{0x34567891, 0x03800012, 0x80008001, 0x90000fac, 63, 0, 0, 0};
    Word sampler[]{0x92, 0, 0, 0};
    auto read = [&]{ return resolve_image(image, sampler, snapshots); };
    auto view = read();
    check(view.address == base + 256 && view.width == 5 && view.height == 3 &&
          view.row_bytes == 256 && view.bytes.data() == storage.data()+256 &&
          view.bytes.size() == 768);
    for (unsigned i = 0; i < 4; ++i) {
        sampler[i] ^= 1;
        reject(read, "unsupported_sampler");
        sampler[i] ^= 1;
    }
    for (unsigned i = 1; i < 8; ++i) {
        constexpr Word bits[]{0, 1<<20, 1u<<31, 1<<20, 1<<16, 1<<4, 1<<21, 1};
        image[i] ^= bits[i];
        reject(read, "unsupported_image");
        image[i] ^= bits[i];
    }
    image[4] = 3;
    reject(read, "unsupported_pitch");
    image[4] = 64;
    reject(read, "unsupported_pitch");
    image[4] = 0;
    image[1] |= 3u<<30;
    image[2] = 0x8000800f;
    check(read().width == 64 && read().row_bytes == 256);
    snapshots[0].data = std::span(storage).first(1023);
    reject(read, "missing_range");
    snapshots[0].data = storage;
    reject([&]{ resolve_image(std::span(image).first(7), sampler, snapshots); },
           "invalid_image_descriptor");

    // Indirect CX updates for a single uncompressed, linear RGBA8 attachment.
    Word pairs[]{0x318, 0x34567891, 0x390, 0x12, 0x31b, 0, 0x31c, 0x8028,
                 0x31d, 0, 0x3b0, (63<<14) | 2, 0x3b8, 0x09000000};
    Word words[]{0xc0039f00, 0x8000, 0, 0x80000000, 7, 0xc0012d00, 3, 2};
    Snapshot table[]{{0x8000, {reinterpret_cast<const uint8_t*>(pairs), sizeof pairs}}};
    auto target = [&] {
        auto events = CommandReducer{}.reduce({words, table});
        return resolve_target(events.at(0), snapshots);
    };
    view = target();
    check(view.address == base+256 && view.width == 64 && view.height == 3 &&
          view.bytes.data() == storage.data()+256 && view.bytes.size() == 768);
    words[4] = 6;
    reject(target, "missing_register");
    words[4] = 7;
    for (auto i : {3,5,7,9,11,13}) {
        pairs[i] ^= i == 3 ? 256 : i == 11 ? (1<<28) : 1;
        reject(target, "unsupported_target");
        pairs[i] ^= i == 3 ? 256 : i == 11 ? (1<<28) : 1;
    }
}
