#pragma once
#include <array>
#include <cstdint>

inline auto generated_volume_shader() {
    using W = uint32_t;
    const auto coord = [](W s, W shift, W v) {
        return s | ((128 + shift) << 9) | ((256 + v) << 18);
    };
    const auto scalar = [](W n, W dst, W base) {
        return (0x3du << 26) | ((8 + n) << 18) | (dst << 6) | (base / 2);
    };
    constexpr W shl = 0xd746u << 16, null = 125u << 25, vcc = 106, wait = 0xbf8cc07fu;
    constexpr W end = 0xbf810000u, store = 0xf0000000u | (8u << 18);
    const auto pair = [](W op, W dst, W a, W b) { return op | (dst << 16) | (b << 8) | a; };
    const auto add = [](W dst, W a, W b) { return (37u << 25) | (dst << 17) | (b << 9) | a; };
    const auto mul = [](W a, W b) { return a | ((256 + b) << 9) | (128u << 18); };
    const auto indexed = [](W i) { return (128u << 24) | (2u << 16) | (i << 8) | i; };
    constexpr W mask = 0x87800000u, load = 0xe0000000u | (1u << 13);
    const std::array<W, 52> volume{
        0xbfa00000u | 3, shl | 1, coord(17, 3, 1), shl | 3, coord(16, 3, 0),
        scalar(2, 20, 12), null | 32, wait, pair(0xbf000000u, 10, 18, 22),
        0x7d880000u | (1 << 9) | 21, 0x7d880000u | (3 << 9) | 249, 0x06869000u | 20,
        pair(0x85800000u, 20, 126, 128), pair(mask, vcc, vcc, 20), pair(mask, vcc, 16, vcc),
        pair(0xbe800000u, vcc, vcc, 36), 0xbf880000u | 34, scalar(1, vcc, 12), null, wait,
        0xd5690000u, mul(vcc, 1), 0xd5690000u | 2, mul(vcc + 1, 3),
        scalar(0, vcc, 12), null | 8, wait, pair(0x93000000u, vcc, vcc, 18),
        scalar(2, 20, 12), null | 16, wait, add(4, 20, 3),
        0xd76d0000u, vcc | (258u << 9) | (256u << 18), add(5, 21, 1),
        add(6, 249, 22), 0x86860600u | 18, add(1, 129, 0), add(2, 130, 0), add(3, 131, 0),
        load, indexed(0), load, indexed(1), load, indexed(2), load, indexed(3),
        0xbf8c3f70u, store | (15u << 8) | (2u << 3), 4, end};
    return volume;
}
