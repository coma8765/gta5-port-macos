#include "gpu/scoped_volume_layout.hpp"

#include <algorithm>
#include <array>
#include <bitset>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;
namespace {
constexpr Address base = (Address{0xab} << 40) | 0x12340000;
constexpr Address limit = Address{1} << 48;
constexpr std::size_t block = 65536;

constexpr std::array<Word,8> descriptor(Word width, Word height, Word depth, Address address = base) {
    return {Word(address >> 8), Word(address >> 40) | (11u << 20) | ((width-1) << 30),
            ((width-1) >> 2) | ((height-1) << 14), 0xa0900004, depth-1, 0x700000, 0, 0};
}

void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped volume layout mismatch");
}

void reject(std::string_view reason, auto action) {
    try { action(); }
    catch (const Error& error) { check(reason == error.reason); return; }
    throw std::runtime_error("invalid volume accepted");
}
}

int main() {
    const auto full = scoped_volume_layout(descriptor(32,32,32));
    check(full.bytes == block && full.offset(31,31,31) == block-2);
    // Independent one-hot positions from the thick 0x109 two-byte equation.
    constexpr std::array<unsigned,5> xbits{1,6,9,12,15}, ybits{3,5,8,11,14}, zbits{2,4,7,10,13};
    for (Word bit = 0; bit < 5; ++bit) {
        check(full.offset(1u << bit,0,0) == (1u << xbits[bit]));
        check(full.offset(0,1u << bit,0) == (1u << ybits[bit]));
        check(full.offset(0,0,1u << bit) == (1u << zbits[bit]));
    }
    std::bitset<block/2> seen;
    for (Word z = 0; z < 32; ++z)
        for (Word y = 0; y < 32; ++y)
            for (Word x = 0; x < 32; ++x) {
                const auto offset = full.offset(x,y,z);
                check(!(offset % 2) && offset < block && !seen.test(offset/2));
                seen.set(offset/2);
            }
    check(seen.all());

    constexpr auto image = descriptor(509,124,64);
    const auto v = scoped_volume_layout(image);
    check(v.address == base && v.width == 509 && v.height == 124 && v.depth == 64);
    check(v.bytes == 128*block && v.offset(32,0,0) == block &&
          v.offset(0,32,0) == 16*block && v.offset(0,0,32) == 64*block);
    check(v.offset(508,123,63) == v.bytes - 324);
    reject("scoped_volume_coordinates", [&] { v.offset(509,0,0); });
    reject("scoped_volume_coordinates", [&] { v.offset(0,124,0); });
    reject("scoped_volume_coordinates", [&] { v.offset(0,0,64); });
    const auto odd = scoped_volume_layout(descriptor(33,33,33));
    check(odd.bytes == 8*block && odd.offset(32,32,32) == 7*block);
    reject("scoped_volume_coordinates", [&] { odd.offset(0,0,33); });

    const auto last = scoped_volume_layout(descriptor(1,1,1,limit-block));
    check(last.address + last.bytes == limit && last.offset(0,0,0) == 0);
    reject("buffer_overflow", [] { scoped_volume_layout(descriptor(1,1,33,limit-block)); });
    reject("invalid_scoped_volume_base", [] { scoped_volume_layout(descriptor(1,1,1,0)); });
    reject("invalid_scoped_volume_base", [] { scoped_volume_layout(descriptor(1,1,1,base+256)); });
    constexpr auto unsupported = "unsupported_scoped_volume_layout";
    auto sampled = image;
    sampled[1] = (sampled[1] & 0xc00000ffu) | (13u << 20);
    sampled[3] = 0xa0900204;
    const auto view = scoped_sampled_volume_layout(sampled);
    check(view.address == v.address && view.width == v.width && view.height == v.height &&
          view.depth == v.depth && view.bytes == 128*block && view.offset(508,123,63) == v.bytes-324);
    reject(unsupported, [&] { scoped_volume_layout(sampled); });
    reject(unsupported, [&] { scoped_sampled_volume_layout(image); });
    reject(unsupported, [&] { scoped_volume_layout(std::span(image).first(7)); });
    std::array<Word,9> oversized{};
    std::ranges::copy(image, oversized.begin());
    reject(unsupported, [&] { scoped_volume_layout(oversized); });
    auto change = [&](unsigned index, Word bits) {
        auto bad = image;
        bad[index] ^= bits;
        reject(unsupported, [&] { scoped_volume_layout(bad); });
        bad = sampled;
        bad[index] ^= bits;
        reject(unsupported, [&] { scoped_sampled_volume_layout(bad); });
    };
    change(1,1u << 20); // format
    change(1,1u << 8);  // min LOD
    change(2,1u << 12);
    change(2,1u << 28);
    change(3,1);        // channel selector
    change(3,0x200);    // alpha selector
    change(3,1u << 16); // mip range
    change(3,1u << 20); // swizzle mode
    change(3,1u << 28); // dimension
    change(4,1u << 13);
    change(4,1u << 16); // base array
    change(5,1u << 4);  // max mip
    change(6,1u << 21); // compression
    change(7,1);
}
