#pragma once

#include "gpu/dcc.hpp"
#include "gpu/guest_surface_write.hpp"
#include "gpu/indexed_sampled.hpp"
#include "gpu/indexed_float_planes.hpp"
#include "gpu/indexed_r8_dcc.hpp"
#include "gpu/linear_color.hpp"
#include "gpu/shader/graphics_users.hpp"
#include "gpu/submission.hpp"

namespace ps5::gpu {
enum class IndexedSurfaceFormat {
    bgra8_unorm, rgb10a2_unorm, rgba8_unorm, bgra8_srgb, rg16_float, rgba16_float, rg11b10_float, r8_unorm,
    r32_float, rgba32_float, rg16_unorm
};

struct IndexedTiledBgraTarget {
    TiledSurface color;
    Address cmask{};
    std::size_t cmask_bytes{};
};

// AnyPS5 7251c7a8 State.cpp DecodeColorBuffer and ColorTargetLayout.cpp
// CmaskLayout. Both INFO values select UNORM with alternate channel swap.
// Bit 13 enables CMASK fast clear, one 4 KiB block per 1024x512 pixels.
inline IndexedTiledBgraTarget indexed_tiled_bgra_target_from_cx(auto&& get, Word slot = 0) {
    if (slot >= 8) throw Error{"invalid_indexed_target_slot", 0};
    const Word stride = 15 * slot;
    auto read = [&](Word reg) -> Word {
        const auto value = get(reg);
        if (!value) throw Error{"missing_tiled_bgra_register", 0, 0xa000 + reg, 4};
        return *value;
    };
    const Word high = read(0x390 + slot), dims = read(0x3b0 + slot), info = read(0x31c + stride);
    if (high > 255 || dims >> 28 || read(0x31b + stride) || (info != 0x8828 && info != 0xa828) ||
        read(0x31d + stride) || read(0x31e + stride) != 0x48 || read(0x3b8 + slot) != 0x4dc6c000)
        throw Error{"unsupported_tiled_bgra_target", 0};
    const auto color = rgba_tiles((Address(read(0x318 + stride)) << 8) | (Address(high) << 40),
                                  1 + (dims >> 14), 1 + (dims & 16383));
    if (info == 0x8828) return {color};
    const Word mask_high = read(0x398 + slot);
    const Address mask = (Address(read(0x31f + stride)) << 8) | (Address(mask_high) << 40);
    const std::size_t bytes = 4096ull * ((color.width+1023)/1024) * ((color.height+511)/512);
    if (mask_high > 255 || !mask || mask % 4096 || read(0x323 + stride) || read(0x324 + stride))
        throw Error{"unsupported_indexed_cmask", 0};
    check_resource_range(mask, bytes);
    if (mask < color.address + color.size && color.address < mask + bytes)
        throw Error{"indexed_cmask_alias", 0, mask, bytes};
    return {color, mask, bytes};
}

// Input snapshots must describe the current ordered contents, including
// any earlier writes. The returned image owns tightly packed Metal rows.
class IndexedSurface {
public:
    const Address address;
    const Word width, height;
    const IndexedSurfaceFormat format;
    const std::size_t bytes;
    const Address key_address;
    const std::size_t key_bytes;
    const bool target;
    const bool arrayed = false;
    std::vector<uint8_t> linear;

    Word pixel_bytes() const {
        if (format == IndexedSurfaceFormat::rgba32_float) return 16;
        if (format == IndexedSurfaceFormat::r8_unorm) return 1;
        return format == IndexedSurfaceFormat::rgba16_float ? 8 : 4;
    }

private:
    // Preserve inactive texels for tiled target writeback.
    std::optional<TiledSurface> tiles;
    std::optional<DccLayout> dcc;
    std::optional<IndexedR8Dcc> r8;
    std::vector<uint8_t> native;
    std::vector<uint8_t> key_padding;

    IndexedSurface(IndexedR8Dcc layout, std::span<const Snapshot> memory)
        : address(layout.address), width(layout.width), height(layout.height),
          format(IndexedSurfaceFormat::r8_unorm), bytes(layout.bytes),
          key_address(layout.key_address), key_bytes(layout.key_bytes), target(layout.target), r8(layout) {
        auto image = layout.read(memory);
        native = std::move(image.native);
        linear = std::move(image.linear);
    }

    IndexedSurface(LinearColor layout, std::span<const Snapshot> memory,
                   IndexedSurfaceFormat kind = IndexedSurfaceFormat::bgra8_unorm, bool writable = true)
        : address(layout.address), width(layout.width), height(layout.height),
          format(kind), bytes(layout.bytes),
          key_address(0), key_bytes(0), target(writable) {
        const auto data = resource_range(address, bytes, memory);
        linear.assign(data.begin(), data.end());
    }

    IndexedSurface(Standard256View layout, std::span<const Snapshot> memory)
        : address(layout.address), width(layout.width), height(layout.height),
          format(layout.format == Standard256Format::rgba8 ? IndexedSurfaceFormat::rgba8_unorm :
                 layout.format == Standard256Format::bgra8_srgb ? IndexedSurfaceFormat::bgra8_srgb :
                 IndexedSurfaceFormat::rgb10a2_unorm), bytes(layout.bytes),
          key_address(0), key_bytes(0), target(false),
          arrayed(layout.format == Standard256Format::rgb10a2_array) {
        // TextureDetile.comp standardOffset, four-byte elements. The low
        // eight address bits select one texel within an 8x8 tile.
        detile(resource_range(address, bytes, memory), [&](Word x, Word y) {
            const auto block = std::size_t(y / 8) * ((width + 7) / 8) + x / 8;
            return block * 256 + (x & 3)*4 + (y & 7)*16 + (x & 4)*32;
        });
    }

    IndexedSurface(TiledSurface layout, std::span<const Snapshot> memory,
                   IndexedSurfaceFormat sampled = IndexedSurfaceFormat::bgra8_unorm)
        : address(layout.address), width(layout.width), height(layout.height),
          format(layout.format == TiledPixelFormat::rg16_float ? IndexedSurfaceFormat::rg16_float :
                 sampled), bytes(layout.size),
          key_address(0), key_bytes(0), target(false) {
        const auto data = resource_range(address, bytes, memory);
        detile(data, [&](Word x, Word y) {
            if (format == IndexedSurfaceFormat::rg16_float) return guest_surface_offset(layout, x, y);
            return standard_texel_offset<128>(width, x, y);
        });
    }

    IndexedSurface(TiledSurface layout, std::span<const Snapshot> memory, bool writable)
        : address(layout.address), width(layout.width), height(layout.height),
          format(layout.format == TiledPixelFormat::rgba32_float ? IndexedSurfaceFormat::rgba32_float :
                 IndexedSurfaceFormat::rgba16_float), bytes(layout.size),
          key_address(0), key_bytes(0), target(writable), tiles(layout) {
        const auto data = resource_range(address,bytes,memory);
        if (writable) native.assign(data.begin(),data.end());
        detile(data,[&](Word x, Word y){ return guest_surface_offset(layout,x,y); });
    }

    IndexedSurface(IndexedTiledBgraTarget layout, std::span<const Snapshot> memory)
        : address(layout.color.address), width(layout.color.width), height(layout.color.height),
          format(IndexedSurfaceFormat::bgra8_unorm), bytes(layout.color.size),
          key_address(layout.cmask), key_bytes(layout.cmask_bytes), target(true), tiles(layout.color) {
        const auto data = resource_range(address, bytes, memory);
        native.assign(data.begin(), data.end());
        // Draw.cpp readCmask/materializeCmaskClearOf. For uniform zero
        // codes the checked zero clear words apply only to active pixels.
        if (key_bytes) {
            const auto mask = resource_range(key_address, key_bytes, memory);
            if (std::ranges::all_of(mask, [](uint8_t v) { return v == 0; })) {
                linear.resize(std::size_t(width) * height * 4);
                return;
            }
            if (!std::ranges::all_of(mask, [](uint8_t v) { return v == 0xff; }))
                throw Error{"unsupported_indexed_cmask_codes", 0, key_address, key_bytes};
        }
        detile(data, [&](Word x, Word y) { return guest_surface_offset(layout.color, x, y); });
    }

    // Single-level UNORM/sRGB and RGB11_FLOAT use the same four-byte R_X equation.
    // Keep their native channel order for upload, including BGRA and sRGB.
    IndexedSurface(DccCaptureRanges ranges, Word dims, IndexedSurfaceFormat kind,
                   std::optional<Word> clear_word, std::span<const Snapshot> memory,
                   bool render_target = true)
        : address(ranges.address), width(1 + (dims >> 14)), height(1 + (dims & 16383)),
          format(kind), bytes(ranges.bytes), key_address(ranges.key_address),
          key_bytes(ranges.key_bytes), target(render_target), tiles(rgba_tiles(address,width,height)) {
        const auto keys = resource_range(key_address,key_bytes,memory);
        const auto key = keys.front();
        if (!std::ranges::all_of(keys,[key](uint8_t k) { return k == key; }))
            throw Error{"mixed_dcc_keys",0,key_address,key_bytes,"resource"};
        const auto color = resource_range(address,bytes,memory);
        if (key == 0xff || key == 0x10) {
            native.assign(color.begin(),color.end());
            // AnyPS5 7251c7a8 Draw.cpp storeSingleTexels: active texels
            // read their physical 256-byte block's first element. Writeback
            // replaces all active texels and preserves inactive native bytes.
            detile(native,[&](Word x, Word y) {
                const auto offset = guest_surface_offset(*tiles,x,y);
                return key == 0x10 ? offset & ~size_t{255} : offset;
            });
            return;
        }
        // DccMetadata.cpp FillDccClear and DccAlphaOnMsb: STD and ALT
        // select the last channel as alpha, including G for RG16_UNORM.
        // Draw.cpp clearTexel copies the low register verbatim for 32 bpp.
        Word texel;
        if (key == 0x20) {
            if (!clear_word) throw Error{"missing_dcc_clear_word",0};
            texel = *clear_word;
        } else {
            if (key & 0x3f) throw Error{"unsupported_dcc_key",0,key_address,key_bytes,"resource"};
            if (kind == IndexedSurfaceFormat::rg11b10_float) {
                // AnyPS5 FillDccClear and One: a three-channel format has no
                // alpha channel. Encode 1.0 at each unsigned float width.
                constexpr Word ones = 0x3c0u | (0x3c0u << 11) | (0x1e0u << 22);
                texel = (key & 0x80) ? ones : 0;
            } else {
                const Word alpha = kind == IndexedSurfaceFormat::rg16_unorm ? 0xffff0000u : 0xff000000u;
                texel = ((key & 0x80) ? ~alpha : 0) | ((key & 0x40) ? alpha : 0);
            }
        }
        // Draw.cpp writeTexels materializes uniform clears over all padding.
        native.resize(bytes);
        for (size_t i = 0; i < bytes; i += 4)
            std::memcpy(native.data()+i,&texel,4);
        linear.assign(native.begin(),native.begin()+size_t(width)*height*4);
    }

    IndexedSurface(FloatDccTarget layout, std::span<const Snapshot> memory, bool render_target)
        : address(layout.color.address), width(layout.color.width), height(layout.color.height),
          format(layout.color.format == TiledPixelFormat::rgba32_float ?
                 IndexedSurfaceFormat::rgba32_float : IndexedSurfaceFormat::rgba16_float), bytes(layout.color.size),
          key_address(layout.key_address),
          key_bytes(render_target ? float_dcc_key_extent(layout, memory) : layout.key_bytes),
          target(render_target), tiles(layout.color) {
        const auto keys = resource_range(key_address, key_bytes, memory);
        const auto active = keys.first(layout.key_bytes);
        const auto key = active.front();
        if (!std::ranges::all_of(active, [key](uint8_t b) { return b == key; }))
            throw Error{"mixed_dcc_keys", 0, key_address, layout.key_bytes, "resource"};
        // AnyPS5 Draw.cpp writeTexels and DccMetadata.cpp FillDccClear.
        // Uniform clear keys select RGB and alpha independently. Each
        // channel stores IEEE half or single 1.0 or 0.0 in guest byte order.
        const auto color = resource_range(address, bytes, memory);
        if (key == 0xff) native.assign(color.begin(), color.end());
        else if (format == IndexedSurfaceFormat::rgba32_float) {
            // ExpandSingleBlocks repeats the first texel of each 256-byte block.
            if (key != 0x10 && (key & 0x3f))
                throw Error{"unsupported_dcc_key", 0, key_address, layout.key_bytes, "resource"};
            native.resize(bytes);
            const Word rgb = (key & 0x80) ? 0x3f800000u : 0;
            const std::array<Word,4> clear{rgb,rgb,rgb,(key & 0x40) ? 0x3f800000u : 0};
            const auto pixel = std::bit_cast<std::array<uint8_t,16>>(clear);
            for (size_t i=0; i<bytes; i+=16)
                std::memcpy(native.data()+i,key == 0x10 ? color.data()+(i/256)*256 : pixel.data(),16);
        } else {
            if (key & 0x3f) throw Error{"unsupported_dcc_key", 0, key_address, layout.key_bytes, "resource"};
            native.resize(bytes);
            const uint8_t rgb = (key & 0x80) ? 0x3c : 0;
            for (size_t i=0; i<bytes; i+=8) {
                native[i+1] = native[i+3] = native[i+5] = rgb;
                native[i+7] = (key & 0x40) ? 0x3c : 0;
            }
        }
        const auto tail = keys.subspan(layout.key_bytes);
        key_padding.assign(tail.begin(), tail.end());
        detile(native, [&](Word x, Word y) { return guest_surface_offset(layout.color, x, y); });
    }

    // FillTiledMipLayout places level zero after the tail and level one.
    // Keep both complete planes for alias checks and ordered writeback.
    IndexedSurface(DccCaptureRanges packed, std::span<const Snapshot> memory)
        : address(packed.address), width(256), height(256),
          format(IndexedSurfaceFormat::rg11b10_float), bytes(packed.bytes),
          key_address(packed.key_address), key_bytes(packed.key_bytes), target(true),
          tiles(rgba_tiles(address + 2*65536, width, height)) {
        const auto keys = resource_range(key_address, key_bytes, memory);
        native = materialize_packed_mips(resource_range(address,bytes,memory),keys);
        detile(std::span(native).subspan(tiles->address - address),
               [&](Word x, Word y) { return guest_surface_offset(*tiles, x, y); });
    }

    IndexedSurface(DccLayout layout, std::span<const Snapshot> memory)
        : address(layout.address), width(layout.width), height(layout.height),
          format(IndexedSurfaceFormat::rgb10a2_unorm), bytes(layout.bytes),
          key_address(layout.key_address), key_bytes(layout.key_bytes), target(layout.render_target),
          tiles(color_tiles(address, width, height, TiledPixelFormat::rgb10a2_unorm)), dcc(layout) {
        const auto keys = resource_range(key_address, key_bytes, memory);
        const auto color = resource_range(address, bytes, memory);
        auto data = dcc_materialize_color(layout, {key_address, keys}, {address, color});
        detile(data, [&](Word x, Word y) { return guest_surface_offset(*tiles, x, y); });
        if (target) native = std::move(data);
    }

    void detile(std::span<const uint8_t> data, auto&& offset) {
        const auto stride = pixel_bytes();
        linear.resize(std::size_t(width) * height * stride);
        for (Word y = 0; y < height; ++y)
            for (Word x = 0; x < width; ++x)
                std::memcpy(linear.data() + (std::size_t(y) * width + x) * stride,
                            data.data() + offset(x,y), stride);
    }

    friend IndexedSurface indexed_target(const IndexedDrawStep&, std::span<const Snapshot>, Word);
    friend IndexedSurface indexed_texture(std::span<const Word,8>, std::span<const Snapshot>);
    friend std::vector<Resource> indexed_writeback(const IndexedSurface&, std::span<const uint8_t>);
};

inline IndexedSurface indexed_target(const IndexedDrawStep& draw, std::span<const Snapshot> memory,
                                     Word slot = 0) try {
    if (slot >= 8) throw Error{"invalid_indexed_target_slot", 0};
    auto get = [&](Word reg) { return register_value(draw.registers, 0xa000 + reg); };
    const auto info = get(0x31c + 15 * slot);
    if (info == 0x40730 || info == 0x40738)
        return {indexed_plain_float_target(get,slot),memory,true};
    if (info == 0x10008004) return {indexed_r8_dcc_target(get,slot),memory};
    if (info == 0x8004 && get(0x3b8 + slot) == 0x4dc00000)
        return {linear_r8_target_from_cx(get, slot), memory, IndexedSurfaceFormat::r8_unorm};
    if (info == 0x40714 && get(0x3b8 + slot) == 0x4dc00000)
        return {linear_rg16_target_from_cx(get, slot), memory, IndexedSurfaceFormat::rg16_float};
    if (info == 0x8828 && get(0x3b8 + slot) == 0x4dc00000)
        return {linear_bgra_target_from_cx(get, slot), memory};
    if (info == 0x8828 || info == 0xa828) return {indexed_tiled_bgra_target_from_cx(get, slot), memory};
    if (info == 0x10008014 || info == 0x10008828 || info == 0x10008e28) {
        const auto ranges = dcc_capture_ranges(get,slot);
        const auto kind = info == 0x10008014 ? IndexedSurfaceFormat::rg16_unorm :
                          info == 0x10008e28 ? IndexedSurfaceFormat::bgra8_srgb :
                                               IndexedSurfaceFormat::bgra8_unorm;
        return {ranges,*get(0x3b0 + slot),kind,get(0x323 + 15*slot),memory};
    }
    if (info == 0x10008024) return {dcc_target_layout_from_cx(get, slot), memory};
    if (info == 0x10040718) {
        const auto dims = get(0x3b0 + slot);
        if (dims && !(*dims >> 28))
            return {indexed_rgb11_target_ranges(get,slot),*dims,IndexedSurfaceFormat::rg11b10_float,
                    get(0x323 + 15*slot),memory};
        return {dcc_capture_ranges(get, slot), memory};
    }
    if (info == 0x10040730 || info == 0x10040738) return {float_dcc_target_from_cx(get, slot), memory, true};
    throw Error{"unsupported_indexed_target", 0};
} catch (Error& e) {
    e.offset = draw.indices.draw_offset;
    throw;
}

inline IndexedSurface indexed_texture(std::span<const Word,8> d, std::span<const Snapshot> memory) {
    if (d[3] == 0x91b00204 && ((d[1]>>20)&511)==1)
        return {indexed_r8_dcc_sampled(d),memory};
    if (d[3] == 0x90000204 && (d[1] & ~0xc00000ffu) == (22u << 20))
        return {linear_r32_image(d), memory, IndexedSurfaceFormat::r32_float, false};
    if (d[3] == 0x90000204)
        return {linear_r8_image(d), memory, IndexedSurfaceFormat::r8_unorm, false};
    const auto format = (d[1] >> 20) & 0x1ff;
    if (d[3] == 0x91b00fac && (format == 71 || format == 77) && !d[6] && !d[7]) {
        const auto layout = format == 77 ? indexed_plain_rgba32_image(d) :
                                          tiled_image_geometry(d,TiledFormatPolicy::compiled);
        return {layout,memory,false};
    }
    if (d[3] == 0x91b003ac && format == 36) {
        const auto ranges = indexed_float_sample_ranges(d);
        const Word dims = (((d[1] >> 30) | ((d[2] & 4095) << 2)) << 14) | (d[2] >> 14);
        return {ranges,dims,IndexedSurfaceFormat::rg11b10_float,std::nullopt,memory,false};
    }
    if (d[3] == 0x91b00fac && (format == 71 || format == 77)) {
        const auto ranges = format == 77 ? rgba32_dcc_sample_ranges(d) : rgba16_dcc_sample_ranges(d);
        const auto color = color_tiles(ranges.address, 1 + (d[1] >> 30) + ((d[2] & 4095) << 2),
                                       1 + (d[2] >> 14), format == 77 ?
                                       TiledPixelFormat::rgba32_float : TiledPixelFormat::rgba16_float);
        return {FloatDccTarget{color, ranges.key_address, ranges.key_bytes}, memory, false};
    }
    if (d[3] == 0x91b00fac) return {dcc_sampled_layout(d), memory};
    if (const auto view = standard_256_view(d)) return {*view, memory};
    if (d[3] == 0x91b0022c && format == 23) {
        const auto ranges = rg16_dcc_sample_ranges(d);
        const Word dims = (((d[1]>>30) + ((d[2]&4095)<<2))<<14) | (d[2]>>14);
        return {ranges,dims,IndexedSurfaceFormat::rg16_unorm,std::nullopt,memory,false};
    }
    if (d[3] == 0x91b0022c) return {tiled_image_geometry(d, TiledFormatPolicy::compiled), memory};
    if ((format != 56 && format != 130) || (d[1] & ~0xdff000ffu) || (d[2] & ~0x0fffcfffu) ||
        d[3] != 0x90900f2e || d[4] || d[5] != 0x700000 || d[6] || d[7])
        throw Error{"unsupported_indexed_texture", 0};
    // BGRA selectors are carried by the host format. color_tiles supplies
    // the common 32-bit 64 KiB block extent only, not the R_X equation.
    const auto tiles = rgba_tiles((Address(d[0]) << 8) | (Address(d[1] & 255) << 40),
                                  1 + (d[1] >> 30) + ((d[2] & 4095) << 2), 1 + (d[2] >> 14));
    // AnyPS5 TextureFormat.cpp maps 130 to RGBA8_SRGB. The BGRA view
    // implements the T# selectors and converts only RGB during sampling.
    return {tiles, memory, format == 130 ? IndexedSurfaceFormat::bgra8_srgb : IndexedSurfaceFormat::bgra8_unorm};
}

// Only for shader bindings proven to use a direct T# at fragment s[0:7].
inline IndexedSurface indexed_texture(const IndexedDrawStep& draw, std::span<const Snapshot> memory) try {
    const auto users = graphics_users(draw, false);
    if (users.words.size() < 8) throw Error{"short_indexed_texture_descriptor", 0};
    return indexed_texture(std::span(users.words).first<8>(), memory);
} catch (Error& e) {
    e.offset = draw.indices.draw_offset;
    throw;
}

inline bool indexed_surfaces_overlap(const IndexedSurface& a, const IndexedSurface& b) {
    const auto overlaps = [&](Address base, std::size_t size) {
        return size && ((base < b.address + b.bytes && b.address < base + size) ||
            (b.key_bytes && base < b.key_address + b.key_bytes && b.key_address < base + size));
    };
    return overlaps(a.address, a.bytes) || overlaps(a.key_address, a.key_bytes);
}

// Stage both resources together. The caller publishes them atomically only
// once rendering succeeded. No mutation of the input capture or snapshots.
inline std::vector<Resource> indexed_writeback(const IndexedSurface& target, std::span<const uint8_t> linear) {
    if (!target.target || linear.size() != std::size_t(target.width) * target.height * target.pixel_bytes())
        throw Error{"invalid_indexed_writeback", 0, target.address, linear.size(), "resource"};
    std::vector<Resource> out;
    if (target.r8) return target.r8->writeback(target.native,linear);
    if (!target.tiles) {
        out.push_back({target.address, {linear.begin(), linear.end()}});
        return out;
    }
    auto data = target.native;
    write_guest_surface(*target.tiles, linear, std::span(data).subspan(target.tiles->address - target.address));
    if (!target.dcc) {
        out.push_back({target.address, std::move(data)});
        if (target.key_bytes) {
            std::vector<uint8_t> keys(target.key_bytes, 0xff);
            std::ranges::copy(target.key_padding, std::span(keys).last(target.key_padding.size()).begin());
            out.push_back({target.key_address, std::move(keys)});
        }
        return out;
    }
    const auto& layout = *target.dcc;
    auto keys = dcc_output_keys(layout, {layout.address, data});
    out.push_back({layout.address, std::move(data)});
    out.push_back({layout.key_address, std::move(keys)});
    return out;
}
}
