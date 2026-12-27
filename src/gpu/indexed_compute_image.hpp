#pragma once

#include "gpu/dcc.hpp"
#include "gpu/indexed_compute_buffers.hpp"
#include "gpu/indexed_copy_views.hpp"
#include "gpu/indexed_float_planes.hpp"
#include "gpu/indexed_mesh_targets.hpp"
#include "gpu/indexed_mip.hpp"
#include "gpu/indexed_r16_mip.hpp"
#include "gpu/indexed_r16_volume.hpp"
#include "gpu/indexed_z16.hpp"
#include "gpu/linear_color.hpp"
#include "gpu/scoped_storage_array.hpp"
#include "gpu/scoped_volume_layout.hpp"

namespace ps5::gpu {
struct IndexedComputeImage {
    BufferRange range;
    std::span<const uint8_t> bytes;
    Word width, height, depth, texel_bytes;
    bool volume;
    BufferRange keys{};
    std::span<const uint8_t> metadata{};
    enum class Layout { standard, linear_rg16_array, tiled_rg16_2d, linear_r8_2d, linear_rg16_2d,
                        tiled_r16_volume, tiled_r16_mip, standard_rgb11, standard_half4, tiled_z16_array,
                        standard_half4_4kb };
    Layout layout{};
    Word level{};

    bool dense() const {
        return layout == Layout::linear_rg16_array || layout == Layout::linear_r8_2d ||
               layout == Layout::linear_rg16_2d;
    }
    bool standard_half4() const {
        return layout == Layout::standard_half4 || layout == Layout::standard_half4_4kb;
    }
    bool two_dimensional() const {
        return layout == Layout::standard_rgb11 || standard_half4() ||
               layout == Layout::tiled_r16_mip || layout == Layout::tiled_rg16_2d || layout == Layout::linear_r8_2d ||
               layout == Layout::linear_rg16_2d;
    }

    size_t offset(Word x, Word y, Word z) const {
        if (layout == Layout::tiled_r16_volume)
            return IndexedR16Volume{range.address,range.bytes,width,height,depth}.offset(x,y,z);
        if (layout != Layout::standard) {
            if (x >= width || y >= height || z)
                throw Error{"scoped_storage_coordinates",0,range.address,range.bytes,"resource"};
            if (layout == Layout::tiled_z16_array)
                return indexed_depth_offset(width,2,x,y);
            if (layout == Layout::tiled_r16_mip)
                return IndexedR16Mip{range.address,range.bytes,width,height,level}.offset(x,y);
            // TextureDetile.comp standardOffset and standard64Extra use
            // thin standard blocks without the R_X pipe XOR.
            if (layout == Layout::standard_rgb11) return standard_texel_offset<128>(width,x,y);
            if (standard_half4()) {
                // The eight-byte standard equation addresses 32x16 texels
                // per 4 KiB block, or 128x64 per 64 KiB block.
                const Word w = layout == Layout::standard_half4_4kb ? 32 : 128;
                const Word h = w/2;
                const size_t block = size_t(y/h)*((width+w-1)/w)+x/w;
                return block*w*h*8 + indexed_mip_detail::bc1_offset(x%w,y%h);
            }
            if (dense()) return (size_t(y)*width+x)*texel_bytes;
            return guest_surface_offset({range.address,width,height,range.bytes},x,y);
        }
        if (keys.bytes) {
            if (x >= width || y >= height || z >= depth)
                throw Error{"scoped_storage_coordinates",0,range.address,range.bytes,"resource"};
            if (volume) {
                const TiledSurface slice{range.address,width,height,range.bytes/depth,TiledPixelFormat::rgba16_float};
                return indexed_volume_offset(slice,x,y,z);
            }
            // TextureTiling.cpp FillTiledMipLayout: a nine-level 256²
            // R64KBX chain stores the tail and level one before mip zero.
            // Equation 27 (four-byte texels) XORs the layer into pipe bits.
            const TiledSurface mip{range.address,width,height,4*65536};
            const Word layer_xor = ((z&1)<<11) | ((z&2)<<9) | ((z&4)<<7);
            return z*6*65536 + 2*65536 + (guest_surface_offset(mip,x,y)^layer_xor);
        }
        if (volume)
            return ScopedVolumeLayout{range.address,range.bytes,width,height,depth}.offset(x,y,z);
        return ScopedStorageArray{range.address,range.bytes,width,height,depth,texel_bytes}.offset(x,y,z);
    }
};

inline LinearColor indexed_linear_r8_uint(std::span<const Word,8> d) {
    const auto output = indexed_copy_destination(d);
    if (d[3] != 0x90000204 || !output) throw Error{"unsupported_indexed_r8_storage",0};
    return {output->color.address,1 + (d[1] >> 30) + ((d[2] & 4095) << 2),
            1 + (d[2] >> 14),output->color.bytes};
}

namespace indexed_storage_detail {
inline bool linear_rg16(const std::array<Word,8>& d) {
    return (d[1] & ~0xc00000ffu) == (29u << 20) && d[3] == 0xd000022c && d[5] == 0x700000;
}

inline IndexedComputeImage linear_rg16_image(const std::array<Word,8>& d) {
    const auto r = linear_data_image(d);
    IndexedComputeImage image{{r.address,r.bytes},{},r.width,r.height,1,4,false};
    image.layout = d[3] == 0x9000022c ? IndexedComputeImage::Layout::linear_rg16_2d
                                    : IndexedComputeImage::Layout::linear_rg16_array;
    return image;
}

inline void check_keys(const IndexedComputeImage& image) {
    const auto key = image.metadata.front();
    if (!std::ranges::all_of(image.metadata,[key](auto k) { return k == key; }))
        throw Error{"mixed_dcc_keys",0,image.keys.address,image.keys.bytes};
    if (key != 0xff && key != 0x10 && (key & (image.volume ? 0x3f : 0xff)))
        throw Error{"unsupported_dcc_key",0,image.keys.address,image.keys.bytes};
}

inline IndexedComputeImage resolve(const std::array<Word,8>& d,
                                   std::span<const Snapshot> memory, bool sampled) {
    IndexedComputeImage image{};
    if (sampled && d[3] != 0x91b00fac) throw Error{"unsupported_indexed_array_layout",0};
    if ((d[1]&0x1ff00000u) == (13u<<20) && d[3]>>28 == 9) {
        // The uint storage binding reflects expanded RGBA selectors. The
        // physical format and selected subresource stay those of the raw T#.
        if ((d[3]&0xfffu) != 0xfac) throw Error{"unsupported_indexed_r16_storage",0};
        auto raw = d;
        raw[3] = (d[3]&~0xfffu) | 0x204;
        const auto v = indexed_r16_mip(raw);
        image = {{v.address,v.bytes},{},v.width,v.height,1,2,false};
        image.layout = IndexedComputeImage::Layout::tiled_r16_mip;
        image.level = v.level;
    } else if (d[3] == 0x90500fac) {
        const auto v = indexed_mip_layout(d);
        if (v.format != IndexedMipFormat::rgba16_float || v.tile_mode != 5 || v.levels != 1)
            throw Error{"unsupported_indexed_half4_storage",0};
        image = {{v.address,v.bytes},{},v.width,v.height,1,8,false};
        image.layout = IndexedComputeImage::Layout::standard_half4_4kb;
    } else if (d[3] == 0x90900fac) {
        auto raw = d;
        const bool rgb11 = ((d[1]>>20)&511)==36;
        if (rgb11) raw[3] = 0x909003ac;
        const auto v = indexed_float_sample_ranges(raw);
        const Word w = 1+(d[1]>>30)+((d[2]&4095)<<2), h = 1+(d[2]>>14);
        image = {{v.address,v.bytes},{},w,h,1,rgb11 ? 4u : 8u,false};
        image.layout = rgb11 ? IndexedComputeImage::Layout::standard_rgb11 :
                               IndexedComputeImage::Layout::standard_half4;
    } else if (d[3] == 0xa1b00fac && (d[1]&0x1ff00000u) == (13u<<20)) {
        const auto v = indexed_r16_volume(d,true);
        image = {{v.address,v.bytes},{},v.width,v.height,v.depth,2,true};
        image.layout = IndexedComputeImage::Layout::tiled_r16_volume;
    } else if (d[3] == 0xa1b00fac) {
        const auto r = rgba16_dcc_sample_ranges(d);
        const Word w = 1 + (d[1] >> 30) + ((d[2] & 4095) << 2), h = 1 + (d[2] >> 14);
        image = {{r.address,r.bytes},{},w,h,1+d[4],8,true,{r.key_address,r.key_bytes}};
    } else if (sampled || d[3] == 0xd1b00fac) {
        // Format11_11_10UInt, identity selectors, mip zero of nine and
        // slices 0..5. Each image store packs its three fields into X.
        const Word layers = sampled ? 1u : 6u;
        if ((d[1] & ~255u) != 0xc2200000 || d[2] != 0x3fc03f || d[4] != layers-1 ||
            d[5] != 0x700080 || (d[6] & 0xffffff) != 0x6b0000)
            throw Error{"unsupported_indexed_array_layout",0};
        const Address base = (Address(d[0]) << 8) | (Address(d[1] & 255) << 40);
        const Address keys = (Address(d[7]) << 16) | (Address(d[6] >> 24) << 8);
        const auto ranges = packed_mip_planes(base,keys,layers);
        image = {{base,ranges.bytes},{},256,256,layers,4,false,{keys,ranges.key_bytes}};
    } else if (d[3] == 0x90000204) {
        const auto r = indexed_linear_r8_uint(d);
        image = {{r.address,r.bytes},{},r.width,r.height,1,1,false};
        image.layout = IndexedComputeImage::Layout::linear_r8_2d;
    } else if (linear_rg16(d) || d[3] == 0x9000022c) {
        // A mixed dispatch can write a dense RG16_UINT 2D view. Share
        // the sampler's full descriptor and pitch checks. The direct
        // RW array path below still requires its own registered shape.
        image = linear_rg16_image(d);
    } else if (d[3] == 0x91b0022c) {
        // RG16_UINT, SW_64KB_R_X (equation 27), one mip and slice.
        // Only the four-byte block geometry is shared with RGBA8.
        if ((d[1] & ~0xc00000ffu) != (27u << 20) || (d[2] & ~0x0fffcfffu) ||
            d[4] || d[5] != 0x700000 || d[6] || d[7])
            throw Error{"unsupported_indexed_rg16_storage",0};
        const auto r = rgba_tiles((Address(d[0]) << 8) | (Address(d[1] & 255) << 40),
                                  1 + (d[1] >> 30) + ((d[2] & 4095) << 2),1 + (d[2] >> 14));
        image = {{r.address,r.size},{},r.width,r.height,1,4,false};
        image.layout = IndexedComputeImage::Layout::tiled_rg16_2d;
    } else if (d[3] >> 28 == 0xa) {
        const auto v = scoped_volume_layout(d);
        image = {{v.address,v.bytes},{},v.width,v.height,v.depth,2,true};
    } else {
        const auto a = scoped_storage_array(d);
        image = {{a.address,a.bytes},{},a.width,a.height,a.layers,a.texel_bytes,false};
    }
    if (image.keys.bytes > indexed_range_payload_limit ||
        image.range.bytes > indexed_range_payload_limit - image.keys.bytes ||
        (image.volume && (image.width > 2048 || image.height > 2048 || image.depth > 2048)))
        throw Error{"invalid_indexed_compute_texture_extent",0};
    auto read = [&](BufferRange r) {
        const auto it = std::ranges::find(memory,r.address,&Snapshot::address);
        if (!sampled && (it == memory.end() || it->data.size() != r.bytes))
            throw Error{"indexed_write_extent_mismatch",0,r.address,r.bytes,"resource"};
        return resource_range(r.address,r.bytes,memory);
    };
    image.bytes = read(image.range);
    if (image.keys.bytes) {
        image.metadata = read(image.keys);
        check_keys(image);
    }
    return image;
}

inline size_t linear_size(const IndexedComputeImage& image) {
    const auto limit = image.volume ? 2048u : 16384u;
    using Layout = IndexedComputeImage::Layout;
    const bool supported = image.keys.bytes
        ? (image.volume ? image.texel_bytes == 8 :
           image.width == 256 && image.height == 256 && (image.depth == 6 || image.depth == 1) &&
           image.texel_bytes == 4 && image.range.bytes == image.depth*6*65536)
        : (image.volume ? image.texel_bytes == 2 :
           image.depth == 1 && (image.texel_bytes == 1 || image.texel_bytes == 4 ||
               (image.standard_half4() && image.texel_bytes == 8) ||
               ((image.layout == Layout::tiled_r16_mip || image.layout == Layout::tiled_z16_array) &&
                image.texel_bytes == 2)));
    if (!supported || !image.width || image.width > limit || !image.height || image.height > limit ||
        !image.depth || image.depth > 2048 || image.bytes.size() != image.range.bytes ||
        !image.range.address || image.range.bytes > indexed_range_payload_limit ||
        image.keys.bytes != image.metadata.size() ||
        (image.keys.bytes && (image.range.bytes%256 || image.keys.bytes != image.range.bytes/256)))
        throw Error{"invalid_indexed_compute_texture_extent",0};
    check_resource_range(image.range.address,image.range.bytes);
    if (image.layout != Layout::tiled_r16_mip && image.level)
        throw Error{"invalid_indexed_compute_texture_extent",0};
    if (image.layout == Layout::tiled_z16_array) {
        const size_t padded = size_t((image.width+255)/256)*((image.height+127)/128)*65536;
        if (image.volume || image.depth != 1 || image.texel_bytes != 2 || image.keys.bytes ||
            image.keys.address || image.range.address%65536 || image.range.bytes != padded)
            throw Error{"invalid_indexed_compute_texture_extent",0};
    } else if (image.layout == Layout::tiled_r16_mip) {
        const auto v = indexed_r16_mip(image.range.address,image.level,image.range.bytes);
        if (image.volume || image.depth != 1 || image.texel_bytes != 2 || image.keys.bytes ||
            image.keys.address || v.width != image.width || v.height != image.height ||
            v.bytes != image.range.bytes)
            throw Error{"invalid_indexed_compute_texture_extent",0};
    } else if (image.layout == Layout::standard_half4_4kb) {
        const size_t padded = size_t((image.width+31)/32)*((image.height+15)/16)*4096;
        if (image.volume || image.depth != 1 || image.texel_bytes != 8 || image.keys.bytes ||
            image.keys.address || image.range.address%4096 || image.range.bytes != padded ||
            image.width > 4096 || image.height > 4096)
            throw Error{"invalid_indexed_compute_texture_extent",0};
    } else if (image.layout == Layout::standard_rgb11 || image.layout == Layout::standard_half4) {
        const bool rgb11 = image.layout == Layout::standard_rgb11;
        const Word rows = rgb11 ? 128 : 64;
        const size_t padded = size_t((image.width+127)/128)*((image.height+rows-1)/rows)*65536;
        if (image.volume || image.depth != 1 || image.texel_bytes != (rgb11 ? 4u : 8u) ||
            image.keys.bytes || image.keys.address || image.range.address%65536 ||
            image.range.bytes != padded)
            throw Error{"invalid_indexed_compute_texture_extent",0};
    } else if (image.layout == Layout::tiled_r16_volume) {
        if (!image.volume || image.texel_bytes != 2 || image.keys.bytes || image.keys.address ||
            image.range.bytes != indexed_r16_volume(image.range.address,image.width,image.height,image.depth).bytes)
            throw Error{"invalid_indexed_compute_texture_extent",0};
    } else if (image.layout != Layout::standard) {
        const bool dense = image.dense();
        const Word stride = image.layout == Layout::linear_r8_2d ? 1 : 4;
        const auto expected = dense ? size_t(image.width)*image.height*stride :
            size_t((image.width+127)/128)*((image.height+127)/128)*65536;
        if ((!dense && image.layout != Layout::tiled_rg16_2d) || image.volume ||
            image.depth != 1 || image.texel_bytes != stride || image.keys.bytes || image.keys.address ||
            image.range.bytes != expected || image.range.address % (dense ? 256 : 65536) ||
            (dense && (image.width*stride) % 256))
            throw Error{"invalid_indexed_compute_texture_extent",0};
    }
    if (image.keys.bytes) {
        check_resource_range(image.keys.address,image.keys.bytes);
        if (!image.keys.address || image.keys.address%256 || image.range.address%65536 ||
            (image.keys.address < image.range.address+image.range.bytes &&
             image.range.address < image.keys.address+image.keys.bytes))
            throw Error{"invalid_dcc_range",0,image.keys.address,image.keys.bytes};
        check_keys(image);
    }
    const size_t bytes = size_t(image.width)*image.height*image.depth*image.texel_bytes;
    if (bytes > image.range.bytes) throw Error{"invalid_indexed_compute_texture_extent",0};
    return bytes;
}

inline IndexedMeshTargets layered(const IndexedComputeImage& image) {
    return {image.width,image.height,image.depth,{{image.range,image.keys,15,false}}};
}

inline std::array<Snapshot,2> planes(const IndexedComputeImage& image) {
    return {{{image.range.address,image.bytes},{image.keys.address,image.metadata}}};
}

inline void active_texels(const IndexedComputeImage& image, auto copy) {
    size_t linear = 0;
    for (Word z=0; z<image.depth; ++z)
        for (Word y=0; y<image.height; ++y)
            for (Word x=0; x<image.width; ++x) {
                const size_t offset = image.offset(x,y,z);
                if (offset > image.bytes.size()-image.texel_bytes)
                    throw Error{"invalid_indexed_compute_texture_offset",0};
                copy(linear,offset,image.texel_bytes);
                linear += image.texel_bytes;
            }
}
}

// Storage textures expose the raw integer payload written by the shader.
// Resolve the complete backing, including unaddressed mip levels and DCC.
// Program identity, access mode and aliases with other bindings are checked
// separately by the dispatch owner.
inline IndexedComputeImage indexed_storage_view(const std::array<Word,8>& d,
                                                std::span<const Snapshot> memory) {
    return indexed_storage_detail::resolve(d,memory,false);
}

inline IndexedComputeImage indexed_sampled_packed_view(const std::array<Word,8>& d,
                                                       std::span<const Snapshot> memory) {
    return indexed_storage_detail::resolve(d,memory,true);
}

inline IndexedComputeImage indexed_packed_cube(std::span<const Word> d,
                                                std::span<const Snapshot> memory) {
    const auto r = packed_cube_view(d);
    IndexedComputeImage image{{r.address,r.bytes},{},256,256,6,4,false,{r.key_address,r.key_bytes}};
    image.bytes = resource_range(r.address,r.bytes,memory);
    image.metadata = resource_range(r.key_address,r.key_bytes,memory);
    indexed_storage_detail::check_keys(image);
    return image;
}

inline std::vector<uint8_t> indexed_storage_linear(const IndexedComputeImage& image) {
    using namespace indexed_storage_detail;
    const auto size = linear_size(image);
    if (image.volume && image.keys.bytes)
        return indexed_mesh_linear(layered(image),0,planes(image));
    std::vector<uint8_t> linear(size);
    if (image.keys.bytes && !image.metadata.front()) return linear;
    active_texels(image,[&](size_t dst, size_t src, size_t n) {
        if (image.keys.bytes && image.metadata.front() == 0x10) src &= ~size_t{255};
        std::memcpy(linear.data()+dst,image.bytes.data()+src,n);
    });
    return linear;
}

// AnyPS5 TextureTiling.cpp FillTiledMipLayout, thin 64KiB, four bytes
// per texel. Level one owns block one. Levels two through eight share
// block zero, with the same slice XOR as the four blocks of level zero.
inline std::vector<uint8_t> indexed_packed_cube_level(const IndexedComputeImage& image, Word level) {
    if (level > 8 || image.volume || image.depth != 6 || !image.keys.bytes)
        throw Error{"invalid_indexed_cube_level",0};
    (void)indexed_storage_detail::linear_size(image);
    indexed_storage_detail::check_keys(image);
    if (!level) return indexed_storage_linear(image);
    constexpr Word origin[][2] = {{0,0},{0,0},{64,0},{0,64},{32,0},{0,32},{16,0},{8,16},{0,24}};
    const Word side = 256 >> level;
    std::vector<uint8_t> data(6*side*side*4);
    const auto key = image.metadata.front();
    if (!key) return data;
    const TiledSurface tile{image.range.address,128,128,65536};
    size_t dst = 0;
    for (Word face=0; face<6; ++face) {
        const Word layer_xor = ((face&1)<<11) | ((face&2)<<9) | ((face&4)<<7);
        const size_t base = (face*6 + (level==1))*65536;
        for (Word y=0; y<side; ++y)
            for (Word x=0; x<side; ++x) {
                const auto offset = guest_surface_offset(tile,x+origin[level][0],y+origin[level][1]);
                const size_t src = base + (offset ^ layer_xor);
                std::memcpy(data.data()+dst,image.bytes.data()+(key==0x10 ? src & ~size_t{255} : src),4);
                dst += 4;
            }
    }
    return data;
}

// Multiple disjoint mip views retire into one journal entry. The caller
// seeds it from the acquired backing exactly once before applying overlays.
inline void indexed_storage_overlay(const IndexedComputeImage& image, std::span<const uint8_t> linear,
                                    std::span<uint8_t> backing) {
    using namespace indexed_storage_detail;
    if (image.layout != IndexedComputeImage::Layout::tiled_r16_mip ||
        backing.size() != image.range.bytes || linear.size() != linear_size(image))
        throw Error{"invalid_indexed_compute_texture_result",0};
    active_texels(image,[&](size_t src, size_t dst, size_t n) {
        std::memcpy(backing.data()+dst,linear.data()+src,n);
    });
}

inline std::vector<Resource> indexed_storage_results(const IndexedComputeImage& image,
                                                     std::span<const uint8_t> linear) {
    using namespace indexed_storage_detail;
    if (linear.size() != linear_size(image) || (!image.volume && image.keys.bytes && image.depth != 6))
        throw Error{"invalid_indexed_compute_texture_result",0};
    if (image.volume && image.keys.bytes)
        return indexed_mesh_writeback(layered(image),0,planes(image),linear);

    // Preserve all lower mips and untouched slices when retiring the DCC
    // keys. For ClearSingle, expand the first packed word of each block.
    std::vector<Resource> writes;
    writes.push_back({image.range.address,image.keys.bytes ?
        materialize_packed_mips(image.bytes,image.metadata) :
        std::vector<uint8_t>(image.bytes.begin(),image.bytes.end())});
    auto& color = writes.front().bytes;
    active_texels(image,[&](size_t src, size_t dst, size_t n) {
        std::memcpy(color.data()+dst,linear.data()+src,n);
    });
    if (image.keys.bytes)
        writes.push_back({image.keys.address,std::vector<uint8_t>(image.keys.bytes,0xff)});
    return writes;
}

// The caller resolves the buffer bindings for this grid and authenticates
// the compiled shader. A reflected T# must independently match the complete
// registered direct RW slot. The returned view borrows the acquired version.
inline IndexedComputeImage resolve_indexed_compute_image(
        const SubmissionCapture& capture, const GridStep& grid, std::span<const Snapshot> current,
        const IndexedComputeBuffers& buffers, std::array<Word,8> descriptor) {
    auto require = [&](bool ok, const char* reason) {
        if (!ok) throw Error{reason,grid.offset,0,0,"resource"};
    };
    const auto program = bind_indexed_program(capture.resources,grid);
    auto unchanged = [&](Address address, std::span<const uint8_t> bytes) {
        require(std::ranges::equal(bytes,resource_range(address,bytes.size(),current)),
                "changed_indexed_shader");
    };
    unchanged(program.header_address,program.header);
    unchanged(program.code_address,program.code);
    const auto layout = indexed_compute_layout(program.header_address,program.header);
    require(layout && !layout->words && layout->direct_rw_images.size() == 1,
            "invalid_indexed_compute_image_layout");
    const auto rsrc = register_value(grid.registers,0x2e13);
    const Word slot = layout->direct_rw_images.front();
    require(rsrc && !(*rsrc & 1) && slot + 8 <= ((*rsrc >> 1) & 31),
            "invalid_indexed_compute_users");
    // The direct RG16_FLOAT shader writes one half encoding per uint
    // channel. Reflection may expand RG01 to RGBA on that slot alone.
    if (descriptor[3] == 0xd0000fac && register_value(grid.registers,0x2e40+slot+3) == 0xd000022c) {
        descriptor[3] = 0xd000022c;
        require(indexed_storage_detail::linear_rg16(descriptor),"unverified_indexed_compute_image");
    }
    for (Word i = 0; i < descriptor.size(); ++i)
        require(register_value(grid.registers,0x2e40+slot+i) == descriptor[i],
                "unverified_indexed_compute_image");

    IndexedComputeImage image{};
    if (indexed_storage_detail::linear_rg16(descriptor)) {
        image = indexed_storage_detail::linear_rg16_image(descriptor);
    } else if (descriptor[3] == 0xd1800204 && ((descriptor[1]>>20)&511) == 7) {
        // A single direct R16_UNORM storage slice aliases the uncompressed
        // D16 plane. The float shader writes normalized depth, not FP16 bits.
        const auto z = indexed_z16(descriptor);
        image = {{z.address,z.bytes},{},z.width,z.height,1,2,false};
        image.layout = IndexedComputeImage::Layout::tiled_z16_array;
    } else if (descriptor[3] >> 28 == 0xa) {
        const auto v = scoped_volume_layout(descriptor);
        image = {{v.address,v.bytes},{},v.width,v.height,v.depth,2,true};
    } else {
        const auto a = scoped_storage_array(descriptor);
        image = {{a.address,a.bytes},{},a.width,a.height,a.layers,a.texel_bytes,false};
    }
    const auto range = image.range;
    require(range.bytes <= (128u << 20), "invalid_indexed_compute_texture_extent");
    auto disjoint = [&](BufferRange other) {
        if (!other.bytes) return;
        const bool overlaps = range.address < other.address ?
            other.address - range.address < range.bytes : range.address - other.address < other.bytes;
        if (overlaps)
            throw Error{"indexed_compute_image_alias",grid.offset,range.address,range.bytes,"resource"};
    };
    disjoint({program.header_address,program.header.size()});
    disjoint({program.code_address,program.code.size()});
    for (const auto* b : {&capture.commands,&capture.vertex,&capture.fragment})
        disjoint({b->address,b->words.size()*sizeof(Word)});
    disjoint(buffers.eud);
    for (const auto& b : buffers.buffers) disjoint({b.address,b.bytes.size()});
    for (auto r : buffers.reads) disjoint(r);
    for (auto w : buffers.writes) disjoint(w);

    // The whole padded allocation is written back. Neither a subspan nor
    // a union of adjacent allocations confers ownership of that allocation.
    auto exact = [&](std::span<const Snapshot> memory) {
        const auto it = std::ranges::find(memory,range.address,&Snapshot::address);
        require(it != memory.end() && it->data.size() == range.bytes, "indexed_write_extent_mismatch");
        return resource_range(range.address,range.bytes,memory);
    };
    std::vector<Snapshot> initial;
    for (const auto& r : capture.resources) initial.push_back({r.address,r.bytes});
    exact(initial);
    image.bytes = exact(current);
    return image;
}
}
