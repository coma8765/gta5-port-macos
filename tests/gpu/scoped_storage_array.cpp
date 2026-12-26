#include "gpu/scoped_storage_array.hpp"

#include <array>
#include <bitset>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

namespace {
constexpr Address base = (Address{0x91} << 40) | 0x12340000;
constexpr Address limit = Address{1} << 48;
constexpr std::size_t block = 65536;

constexpr std::array<Word,8> descriptor(Word format, Word width, Word height, Address address = base) {
    return {Word(address >> 8), Word(address >> 40) | (format << 20) | ((width-1) << 30),
            ((width-1) >> 2) | ((height-1) << 14), 0xd1800204, 0, 0x700000, 0, 0};
}

void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped storage array mismatch");
}

void reject(std::string_view reason, auto action) {
    try { action(); }
    catch (const Error& error) { check(reason == error.reason); return; }
    throw std::runtime_error("invalid storage array accepted");
}

void verify(Word format, Word texel_bytes, std::array<Word,8> x, std::array<Word,8> y) {
    const auto layout = scoped_storage_array(descriptor(format,256,256));
    check(layout.address == base && layout.layers == 1 && layout.texel_bytes == texel_bytes &&
          layout.width == 256 && layout.height == 256 && layout.bytes == block * texel_bytes);
    for (Word i = 0; i < 8; ++i) {
        check(layout.offset(1u << i,0,0) == x[i]);
        check(layout.offset(0,1u << i,0) == y[i]);
    }
    // The pipe bits cancel instead of accumulating when both inputs are set.
    check(layout.offset(8,8,0) == (format == 5 ? 64u : 4096u));
    check(layout.offset(16,16,0) == (format == 5 ? 128u : 8192u));
    std::bitset<256*256> seen;
    for (Word row = 0; row < 256; ++row)
        for (Word col = 0; col < 256; ++col) {
            const auto offset = layout.offset(col,row,0);
            check(offset < layout.bytes && !(offset % texel_bytes) && !seen.test(offset / texel_bytes));
            seen.set(offset / texel_bytes);
        }
    check(seen.all());
    reject("scoped_storage_coordinates", [&] { layout.offset(0,0,1); });
    const Word side = format == 5 ? 256 : 128;
    const auto padded = scoped_storage_array(descriptor(format,side+1,side+1));
    check(padded.bytes == 4*block && padded.offset(side,side,0) == 3*block);
    reject("scoped_storage_coordinates", [&] { padded.offset(side+1,0,0); });
    reject("scoped_storage_coordinates", [&] { padded.offset(0,side+1,0); });
    const auto last = scoped_storage_array(descriptor(format,1,1,limit-block));
    check(last.address + last.bytes == limit && last.offset(0,0,0) == 0);
    reject("buffer_overflow", [&] { scoped_storage_array(descriptor(format,side+1,1,limit-block)); });
}
}

int main() {
    // One-hot byte addresses from the mode-24 equations, including block transitions.
    verify(5,1, {1,4,16,0x140,0x200,0x800,0x2400,0x8000},
                {2,8,32,0x100,0x280,0x400,0x1800,0x4000});
    verify(22,4,{4,16,64,0x100,0x2200,0x800,0x8400,0x10000},
                {8,32,128,0x1100,0x200,0x400,0x4800,0x20000});
    reject("invalid_scoped_storage_base", [] { scoped_storage_array(descriptor(5,256,256,0)); });
    // Address bits 8..15 encode pipe/bank XOR, which is outside this contract.
    reject("invalid_scoped_storage_base", [] { scoped_storage_array(descriptor(22,256,256,base+256)); });
    constexpr auto unsupported = "unsupported_scoped_storage_array";
    constexpr auto image = descriptor(5,256,256);
    reject(unsupported, [&] { scoped_storage_array(std::span(image).first(7)); });
    reject(unsupported, [] { scoped_storage_array(descriptor(20,256,256)); });
    auto change = [&](unsigned index, Word bits) {
        auto bad = image;
        bad[index] ^= bits;
        reject(unsupported, [&] { scoped_storage_array(bad); });
    };
    change(1,1u << 8);  // min LOD
    change(1,1u << 29);
    change(2,1u << 12);
    change(2,1u << 28);
    change(3,1);        // selector
    change(3,1u << 16); // last mip
    change(3,1u << 20); // swizzle mode
    change(3,1u << 28); // image type
    change(4,1);        // extra layer
    change(4,1u << 16); // base array
    change(5,1u << 4);  // max mip
    change(6,1u << 21); // compression
    change(7,1);
}
