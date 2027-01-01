#pragma once

#import <Metal/Metal.h>
#include "gpu/indexed_standard_input.hpp"

namespace ps5::gpu {
// AnyPS5 TextureFormat.cpp maps format 50 with canonical selectors to
// A2B10G10R10_UNORM_PACK32 and format 181 to BC7_UNORM_BLOCK.
// Stream each slice without a CPU mirror of the array. The caller checks
// the descriptor and ABI before binding it to a compiled fragment stage.
inline id<MTLTexture> indexed_array_texture(id<MTLDevice> device, const IndexedArrayUse& use,
                                            auto&& stream) {
    const auto info=indexed_standard_input(use.descriptor,use.draw);
    if (!device.hasUnifiedMemory || use.descriptor[3]!=0xd0900fac ||
        (info.bc7 && !device.supportsBCTextureCompression) || info.plane.bytes>indexed_array_limit)
        throw Error{"unsupported_indexed_array_texture",use.draw};
    const auto format=info.bc7 ? MTLPixelFormatBC7_RGBAUnorm : MTLPixelFormatRGB10A2Unorm;
    auto desc=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                       width:info.width height:info.height mipmapped:NO];
    desc.textureType=MTLTextureType2DArray;
    desc.arrayLength=info.layers;
    desc.storageMode=MTLStorageModeShared;
    desc.usage=MTLTextureUsageShaderRead;
    auto texture=[device newTextureWithDescriptor:desc];
    if (!texture) throw Error{"indexed_array_allocation",use.draw};
    size_t next=0;
    const auto side=info.tile_width;
    const auto pitch=(info.width+side-1)/side;
    stream([&](Word layer,Word x,Word y,Word w,Word h,
               std::span<const uint8_t> data) {
        const size_t block=next%info.slice_bytes/65536;
        if (next>=info.plane.bytes || layer!=next/info.slice_bytes ||
            x!=side*(block%pitch) || y!=side*(block/pitch) ||
            w!=std::min(side,info.width-x) || h!=std::min(side,info.height-y))
            throw Error{"invalid_indexed_array_tile",use.draw};
        const size_t row=info.bc7 ? 16*((w+3)/4) : 4*w;
        const size_t rows=info.bc7 ? (h+3)/4 : h;
        if (data.size()!=row*rows) throw Error{"invalid_indexed_array_tile",use.draw};
        [texture replaceRegion:MTLRegionMake2D(x,y,w,h) mipmapLevel:0 slice:layer
                     withBytes:data.data() bytesPerRow:row bytesPerImage:data.size()];
        next+=65536;
    });
    if (next!=info.plane.bytes) throw Error{"incomplete_indexed_array",use.draw};
    return texture;
}
}
