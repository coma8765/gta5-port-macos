#pragma once

#import <Metal/Metal.h>
#include "gpu/indexed_standard_input.hpp"

namespace ps5::gpu {
// AnyPS5 TextureFormat.cpp maps format 50 with canonical selectors to
// A2B10G10R10_UNORM_PACK32. Populate complete slices without a CPU mirror
// of the array. The caller must authenticate the descriptor and the ABI
// before binding this texture to a compiled fragment stage.
inline id<MTLTexture> indexed_array_texture(id<MTLDevice> device, const IndexedArrayUse& use,
                                            auto&& stream) {
    const auto info=indexed_standard_input(use.descriptor,use.draw);
    if (!device.hasUnifiedMemory || use.descriptor[3]!=0xd0900fac ||
        info.plane.bytes>indexed_array_limit)
        throw Error{"unsupported_indexed_array_texture",use.draw};
    auto desc=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGB10A2Unorm
                       width:info.width height:info.height mipmapped:NO];
    desc.textureType=MTLTextureType2DArray;
    desc.arrayLength=info.layers;
    desc.storageMode=MTLStorageModeShared;
    desc.usage=MTLTextureUsageShaderRead;
    auto texture=[device newTextureWithDescriptor:desc];
    if (!texture) throw Error{"indexed_array_allocation",use.draw};
    size_t next=0;
    const auto pitch=(info.width+127)/128;
    stream([&](Word layer,Word x,Word y,Word w,Word h,
               std::span<const uint8_t> data) {
        const size_t block=next%info.slice_bytes/65536;
        if (next>=info.plane.bytes || layer!=next/info.slice_bytes ||
            x!=128*(block%pitch) || y!=128*(block/pitch) ||
            w!=std::min(128u,info.width-x) || h!=std::min(128u,info.height-y) ||
            data.size()!=4*w*h) throw Error{"invalid_indexed_array_tile",use.draw};
        [texture replaceRegion:MTLRegionMake2D(x,y,w,h) mipmapLevel:0 slice:layer
                     withBytes:data.data() bytesPerRow:w*4 bytesPerImage:data.size()];
        next+=65536;
    });
    if (next!=info.plane.bytes) throw Error{"incomplete_indexed_array",use.draw};
    return texture;
}
}
