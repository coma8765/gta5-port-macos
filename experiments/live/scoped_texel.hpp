#pragma once

#include "gpu/linear_color.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace ps5::runtime::live_profile {

struct ScopedTexel {
    uint64_t address;
    std::array<uint8_t, 8> data;
    std::size_t size;
};

namespace scoped_detail {
// IMAGE_STORE here addresses a 2D array. The linear RG16_UINT view
// accepted by linear_data_image is a sampled 2D input only.
inline bool linear_float_store(uint32_t control) {
    return control == 0xd000022c || control == 0xd0000204;
}

// AnyPS5 7251c7a8 SpirvFormatConvert.cpp: NormStoreBits. The product
// fits in 32 bits. Keep its full precision through nearest-even rounding.
inline uint8_t texel_unorm8(uint32_t bits) {
    if ((bits >> 31) || bits > 0x7f800000) return 0;
    if (bits >= 0x3f800000) return 255;
    const auto shift = 150u - (bits >> 23);
    if (shift > 32) return 0;
    const uint64_t scaled = ((bits & 0x7fffff) | 0x800000) * 255u;
    const auto integer = scaled >> shift;
    const auto remainder = scaled - (integer << shift);
    const auto half = uint64_t{1} << (shift - 1);
    return uint8_t(integer + (remainder > half || (remainder == half && (integer & 1))));
}

// F32BitsToSmallFloatRtz: truncate, saturate finite overflow, and
// preserve a nonzero payload if the retained NaN bits would all be lost.
inline uint16_t texel_half_rtz(uint32_t bits) {
    const auto sign = (bits >> 16) & 0x8000;
    const auto exp = (bits >> 23) & 255;
    const auto frac = bits & 0x7fffff;
    const auto top = frac >> 13;
    if (exp == 255) return uint16_t(sign | 0x7c00 | (frac && !top ? 1u : top));
    if (exp >= 143) return uint16_t(sign | 0x7bff);
    if (exp >= 113) return uint16_t(sign | ((exp - 112) << 10) | top);
    if (exp >= 103) return uint16_t(sign | ((frac | 0x800000) >> (126 - exp)));
    return uint16_t(sign);
}
}

// Caller proves a full-width image store at (0,0,0), guest ownership and
// visibility. This pure encoder describes only the bytes at the origin.
inline ScopedTexel encode_scoped_texel(std::span<const uint32_t> d,
                                       const std::array<uint32_t, 4>& raw) {
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_scoped_texel");
    };
    // Graphics/src/GuestTextureResource.cpp: one level, one slice, no
    // metadata or compression. Word 5 permits only the PERF_MOD field.
    require(d.size() == 8);
    const uint64_t address = (uint64_t(d[0]) << 8) | (uint64_t(d[1] & 255) << 40);
    require(address && !(d[1] & ~0x1ff000ffu) && !d[2] && !(d[3] & 0x0e0ff000u) &&
            !d[4] && !(d[5] & ~0x00700000u) && !d[6] && !d[7]);
    const auto type = d[3] >> 28;
    const auto tile = (d[3] >> 20) & 31;
    require(type == 9 || type == 10 || type == 13);
    const auto format = (d[1] >> 20) & 511;
    const auto sel = d[3] & 0xfff;
    // The single-channel image_x kernel stores only X of an R8_UINT
    // 2D array. Z64KBX is valid here only with no pipe/bank XOR.
    if (format == 5) {
        require(type == 13 && tile == 0x18 && !(address & 0xffff) && sel == 0x204);
        return {address, {uint8_t(raw[0] > 255 ? 255 : raw[0])}, 1};
    }
    require(tile == 0 || (tile == 0x1b && !(address & 0xffff)));
    ScopedTexel out{address, {}, format == 71 ? 8u : 4u};
    // TextureFormat.cpp and SpirvImageEmitter.cpp StoreTexel. The only
    // accepted four-component permutations are RGBA and UNORM BGRA.
    if (format == 20) {
        require(sel == 0x204 || sel == 0xfac);
        for (unsigned i = 0; i < 4; ++i) out.data[i] = uint8_t(raw[0] >> (8 * i));
        return out;
    }
    require(format == 56 || format == 60 || format == 71);
    require(sel == 0xfac || (format == 56 && sel == 0xf2e));
    for (unsigned i = 0; i < 4; ++i) {
        const auto lane = ((sel >> (3 * i)) & 7) - 4;
        if (format == 56) out.data[lane] = scoped_detail::texel_unorm8(raw[i]);
        if (format == 60) out.data[lane] = uint8_t(raw[i] > 255 ? 255 : raw[i]);
        if (format == 71) {
            const auto h = scoped_detail::texel_half_rtz(raw[i]);
            out.data[2 * lane] = uint8_t(h);
            out.data[2 * lane + 1] = uint8_t(h >> 8);
        }
    }
    return out;
}

// AnyPS5 TextureTiling.cpp, thin R64KBX for 32-bit texels. A full
// 128x128 block has no padding. A uniform value is invariant under the
// in-block address permutation, so only whole blocks can be filled this way.
// For SW_LINEAR, the same width restriction makes the 256-byte
// aligned pitch equal to the active row size. No padding is overwritten.
inline std::pair<uint64_t, std::vector<uint8_t>> encode_dense_image(
        std::span<const uint32_t> d, const std::array<uint32_t,4>& raw,
        uint32_t groups_x, uint32_t groups_y, uint32_t groups_z) {
    if (d.size() != 8) throw std::runtime_error("unsupported_scoped_dense_image");
    uint32_t width, height;
    uint64_t address;
    size_t bytes;
    const bool float_store = scoped_detail::linear_float_store(d[3]);
    if (d[3] == 0xd0000f2e || float_store) {
        try {
            const auto image = float_store ? gpu::linear_data_image(d.first<8>())
                                           : gpu::linear_bgra_image(d.first<8>());
            address = image.address;
            width = image.width;
            height = image.height;
            bytes = image.bytes;
        } catch (const gpu::Error& e) {
            if (std::string_view(e.reason) == "invalid_linear_bgra_extent" ||
                std::string_view(e.reason) == "invalid_linear_data_extent")
                throw std::runtime_error("invalid_scoped_dense_extent");
            throw std::runtime_error("unsupported_scoped_dense_image");
        }
    } else {
        if ((d[1] & ~0xc00000ffu) != (56u << 20) || (d[2] & ~0x0fffcfffu) ||
            (d[3] != 0xd1b00f2e && d[3] != 0xd1b00fac) ||
            d[4] || (d[5] & ~0x00700000u) || d[6] || d[7])
            throw std::runtime_error("unsupported_scoped_dense_image");
        width = 1 + (d[1] >> 30) + ((d[2] & 4095) << 2);
        height = 1 + (d[2] >> 14);
        bytes = size_t(width) * height * 4;
        address = (uint64_t(d[0]) << 8) | (uint64_t(d[1] & 255) << 40);
    }
    if (!address || address % 65536 || address > (1ull << 48) - bytes ||
        width % 128 || height % 128 || groups_x != width / 8 || groups_y != height / 8 ||
        groups_z != 1 || bytes > (4u << 20))
        throw std::runtime_error("invalid_scoped_dense_extent");
    std::vector<uint8_t> data(bytes);
    if (float_store) {
        // AnyPS5 StoreTexel / EmitFormatStoreComponent: RG16_FLOAT
        // truncates both lanes toward zero, R32_FLOAT preserves X bits.
        const uint32_t pixel = d[3] == 0xd000022c
            ? scoped_detail::texel_half_rtz(raw[0]) | (uint32_t(scoped_detail::texel_half_rtz(raw[1])) << 16)
            : raw[0];
        for (unsigned i = 0; i < 4; ++i) data[i] = uint8_t(pixel >> (8 * i));
    } else {
        for (unsigned channel = 0; channel < 4; ++channel) {
            const auto lane = ((d[3] >> (3 * channel)) & 7) - 4;
            data[lane] = scoped_detail::texel_unorm8(raw[channel]);
        }
    }
    for (size_t at = 4; at < bytes; at += 4)
        std::memcpy(data.data() + at, data.data(), 4);
    return {address, std::move(data)};
}

struct ScopedVolumeRow {
    uint64_t address;
    std::vector<uint8_t> data;
};
struct ScopedVolume {
    uint64_t address;
    std::size_t row_pitch, slice_pitch, footprint;
    std::vector<ScopedVolumeRow> rows;
};

// Requires a recognized volume kernel and a grid covering the full XYZ
// extent. Caller proves source snapshots, ordering and guest visibility.
// Constants use the CB word offsets. Word 3 is never read by this program
// and the caller must not fetch that gap when assembling the local array.
inline ScopedVolume encode_volume(std::span<const uint32_t> user,
                                  std::span<const uint32_t> constants,
                                  std::span<const uint8_t> dense) {
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_scoped_volume");
    };
    require(user.size() == 16 && constants.size() == 12);
    const auto side = constants[8];
    require((side == 1 || side == 16) && constants[9] == side && constants[10] == side);
    require(!constants[4] && !constants[5] && !constants[6]);
    const std::size_t row_bytes = 4 * side;
    const std::size_t dense_bytes = row_bytes * side * side;
    require(constants[0] == row_bytes && constants[1] == 4 &&
            constants[2] == row_bytes * side && dense.size() == dense_bytes);

    // TextureFormat.cpp format 60, identity mapping, 3D, one mip,
    // zero base array and no compression. Width is split between words.
    const uint64_t address = (uint64_t(user[0]) << 8) | (uint64_t(user[1] & 255) << 40);
    const auto last = side - 1;
    require(address && (user[1] & ~255u) == ((60u << 20) | ((last & 3u) << 30)) &&
            user[2] == ((last >> 2) | (last << 14)) && user[4] == last &&
            !(user[5] & ~0x00700000u) && !user[6] && !user[7]);
    const bool tiled = user[3] == 0xa1b00fac;
    require(tiled ? side == 1 && !(address & 0xffff) : user[3] == 0xa0000fac);
    // TextureTiling.cpp DescribeSurface uses thin blocks for R64KBX
    // volumes (128x128 RGBA8, one block, no tail at mipCount=1).
    // ComputeThickLayout aligns linear rows to 256 bytes, not whole slices.
    const std::size_t pitch = tiled ? 512 : 256;
    const std::size_t slice = tiled ? 65536 : pitch * side;
    ScopedVolume out{address, pitch, slice, slice * side, {}};
    constexpr uint64_t limit = uint64_t{1} << 48;
    require(address <= limit - out.footprint);
    const auto input = [&](std::size_t i, std::size_t size) {
        const auto start = uint64_t(user[i]) | (uint64_t(user[i+1] & 65535) << 32);
        require(start && !(start & 3) && start <= limit - size);
        require(start + size <= address || address + out.footprint <= start);
    };
    require(user[9] >> 16 == 1 && user[10] >= dense_bytes && user[11] == 0x5004);
    require(user[13] >> 16 == 16 && user[14] == 3 && user[15] == 0x4dfac);
    input(8, dense_bytes);
    input(12, 48);
    out.rows.reserve(side * side);
    for (std::size_t z = 0; z < side; ++z) {
        for (std::size_t y = 0; y < side; ++y) {
            const auto row = dense.subspan((z * side + y) * row_bytes, row_bytes);
            out.rows.push_back({address + z * slice + y * pitch, {row.begin(), row.end()}});
        }
    }
    return out;
}
}
