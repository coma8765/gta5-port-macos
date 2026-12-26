#include "gpu/indexed_bgra.hpp"
#include <stdexcept>
using namespace ps5::gpu;

int main() {
    constexpr Address base = 0x10000, keys = 0x20000;
    std::array<Word,8> d{base>>8,56u<<20,0,0x91b00f2e,0,0x700000,0x6b0000,keys>>16};
    d[2] = (15<<14) | 3;
    d[1] |= 3u<<30;
    std::vector<uint8_t> bytes(65536,0x34), codes(4096);
    std::array memory{Snapshot{base,bytes},Snapshot{keys,codes}};
    auto check = [](bool valid) { if (!valid) throw std::runtime_error("bad indexed bgra"); };
    auto reject = [&](std::string_view reason) {
        try { (void)indexed_bgra(d,memory); }
        catch (const Error& e) { check(e.reason == reason); return; }
        throw std::runtime_error("accepted invalid bgra");
    };
    for (uint8_t key : {0,0x40,0x80,0xc0}) {
        std::ranges::fill(codes,key);
        auto image = indexed_bgra(d,memory);
        check(image.width == 16 && image.height == 16 && !image.srgb);
        check(image.linear[0] == ((key & 128) ? 255 : 0) && image.linear.back() == ((key & 64) ? 255 : 0));
    }
    std::ranges::fill(codes,0xff);
    d[1] = (130u<<20) | (3u<<30);
    const auto offset = guest_surface_offset(rgba_tiles(base,16,16),7,8);
    bytes[offset] = 0x88;
    auto image = indexed_bgra(d,memory);
    check(image.srgb && image.linear[(8*16+7)*4] == 0x88);
    std::ranges::fill(codes,0x10);
    bytes[offset & ~size_t(255)] = 0x77;
    check(indexed_bgra(d,memory).linear[(8*16+7)*4] == 0x77);
    codes.back() = 0;
    reject("mixed_dcc_keys");
    std::ranges::fill(codes,0x20);
    reject("unsupported_dcc_key");
    d[7] = base>>16;
    reject("invalid_dcc_range");
    d[7] = 0;
    reject("invalid_dcc_range");
    d[6] = 0;
    const auto layout = indexed_bgra_layout(d);
    check(layout.address == base && layout.bytes == bytes.size() && !layout.key_bytes && !layout.key_address);
    const auto plain = indexed_bgra(d,std::span(memory).first(1));
    check(plain.srgb && plain.linear[(8*16+7)*4] == bytes[offset]);
    d[7] = keys>>16;
    reject("unsupported_indexed_bgra");
    d[7] = 0;
    d[1] = 56u<<20;
    d[2] = 0;
    bytes[0] = 0x41;
    const auto pixel = indexed_bgra(d,std::span(memory).first(1));
    check(!pixel.srgb && pixel.linear.size() == 4 && pixel.linear[0] == 0x41);
    memory[0].data = std::span(bytes).first(bytes.size()-1);
    reject("missing_range");
    d[5] = 0;
    reject("unsupported_indexed_bgra");
}
