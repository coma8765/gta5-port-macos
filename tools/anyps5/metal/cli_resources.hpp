#pragma once
#include "bridge_bindings.hpp"
#include <filesystem>
#include <fstream>

namespace bridge {
namespace fs = std::filesystem;

inline Bindings resources(id<MTLDevice> device, const Plan& plan, fs::path path, const fs::path& dir) {
    Bindings out;
    constexpr unsigned extent = 8;
    const std::string prefix = plan.vertex ? "vertex." : "fragment.";
    for (int i = 0; i < int(plan.bytes.size()); ++i) {
        if (!plan.bytes[i]) continue;
        if (i == plan.fault) {
            out.buffers[i] = [device newBufferWithLength:36 options:MTLResourceStorageModeShared];
            require_binding(out.buffers[i] != nil, "fault buffer allocation failed");
            continue;
        }
        const bool push = i == plan.push;
        auto file = (push || i == plan.data) ? path : dir / (prefix+"buffer."+std::to_string(i));
        if (push) file.replace_extension(".push");
        if (i == plan.data) file.replace_extension(".data");
        std::ifstream f(file, std::ios::binary | std::ios::ate);
        const std::streamoff size = f.tellg();
        require_binding(size > 0 && size <= 64*1024*1024 && !(size%4) &&
                        (!push || size_t(size) == plan.bytes[i]), "missing or invalid "+file.string());
        const auto bytes = push ? plan.bytes[i] : size_t(size);
        auto b = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
        require_binding(b && f.seekg(0).read(static_cast<char*>(b.contents),size), "buffer read failed");
        out.buffers[i] = b;
    }
    if (plan.sample_count_word >= 0) {
        require_binding(plan.push >= 0 && unsigned(plan.sample_count_word) < plan.bytes[plan.push]/4,
                        "missing sample-count descriptor");
        auto words = static_cast<const uint32_t*>(out.buffers[plan.push].contents);
        out.verified_sample_limit = 1u << ((words[plan.sample_count_word] >> 16) & 15u);
    }
    for (unsigned i = 0; i < plan.textures.size(); ++i) {
        if (!plan.textures[i]) continue;
        auto file = dir / (prefix+"texture."+std::to_string(i));
        std::ifstream f(file, std::ios::binary);
        constexpr auto row = extent * 4;
        constexpr auto plane = row * extent;
        if (plan.texture_types[i] == MTLTextureType2DMultisample) {
            f.seekg(0,std::ios::end);
            const std::streamoff bytes = f.tellg();
            require_binding(bytes > 0 && bytes <= 8*plane && bytes%plane == 0 &&
                            bytes/plane >= plan.minimum_samples, "missing or short MSAA planes");
            auto planes = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
            require_binding(planes && f.seekg(0).read(static_cast<char*>(planes.contents),bytes),
                            "cannot read MSAA planes");
            out.textures[i] = upload_samples(device,planes,extent,unsigned(bytes/plane));
            continue;
        }
        auto td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                    width:extent height:extent mipmapped:NO];
        td.textureType = plan.texture_types[i];
        if (td.textureType == MTLTextureType2DArray) td.arrayLength = extent;
        if (td.textureType == MTLTextureType3D) td.depth = extent;
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageShaderRead;
        if (plan.depth_inputs[i]) {
            // Depth views need private storage. Read straight into a shared
            // staging allocation and blit all supplied layers once.
            auto bytes = plane*td.arrayLength;
            auto data = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
            require_binding(data && f.read(static_cast<char*>(data.contents),bytes) &&
                            f.peek()==EOF, "invalid Depth32Float input "+file.string());
            auto values = static_cast<const float*>(data.contents);
            for (NSUInteger j=0; j<bytes/sizeof(float); ++j)
                require_binding(values[j]>=0 && values[j]<=1, "invalid depth sample");
            td.pixelFormat = MTLPixelFormatDepth32Float;
            td.storageMode = MTLStorageModePrivate;
            auto texture = [device newTextureWithDescriptor:td];
            auto queue = [device newCommandQueue];
            auto cmd = [queue commandBuffer];
            auto blit = [cmd blitCommandEncoder];
            require_binding(texture && blit, "depth input allocation failed");
            for (NSUInteger layer=0; layer<td.arrayLength; ++layer)
                [blit copyFromBuffer:data sourceOffset:layer*plane sourceBytesPerRow:row
                       sourceBytesPerImage:plane sourceSize:MTLSizeMake(extent,extent,1)
                       toTexture:texture destinationSlice:layer destinationLevel:0
                       destinationOrigin:MTLOriginMake(0,0,0)];
            [blit endEncoding];
            [cmd commit];
            [cmd waitUntilCompleted];
            require_binding(cmd.status==MTLCommandBufferStatusCompleted, "depth input upload failed");
            out.textures[i]=texture;
            continue;
        }
        if (plan.selectors[i]) {
            std::array<uint32_t,extent*extent> selectors;
            require_binding(f.read(reinterpret_cast<char*>(selectors.data()),sizeof(selectors)) &&
                            f.peek() == EOF, "expected packed R32Float sample map");
            out.verified_sample_limit = std::max(out.verified_sample_limit,
                                                 sample_limit(selectors,plan.selectors[i]));
            td.pixelFormat = MTLPixelFormatR32Float;
            auto map = [device newTextureWithDescriptor:td];
            require_binding(map != nil, "sample map allocation failed");
            [map replaceRegion:MTLRegionMake2D(0,0,extent,extent) mipmapLevel:0
                     withBytes:selectors.data() bytesPerRow:row];
            out.textures[i] = map;
            continue;
        }
        // Preserve exact packed fields when an 8-bit normalized conversion
        // would alter the shader's bitcast. Never guess from a file size.
        unsigned component = 1;
        if (!f) {
            f.open(file.string()+".rgba32f",std::ios::binary);
            component = sizeof(float);
            td.pixelFormat = MTLPixelFormatRGBA32Float;
        }
        // Some lookup tables are wider than the diagnostic target.
        // A plain 2D input can declare width and height as two LE uint32s.
        const auto shape = file.string()+".size";
        if (fs::exists(shape)) {
            std::ifstream sizes(shape, std::ios::binary);
            std::array<uint32_t,2> dims{};
            require_binding(td.textureType == MTLTextureType2D &&
                            sizes.read(reinterpret_cast<char*>(dims.data()),sizeof(dims)) &&
                            sizes.peek() == EOF && dims[0] && dims[0] <= 4096 &&
                            dims[1] && dims[1] <= 4096 &&
                            dims[0]*dims[1] <= 16u*1024u*1024u/component,
                            "invalid 2D texture dimensions");
            td.width = dims[0];
            td.height = dims[1];
        }
        const size_t pitch = td.width * 4 * component;
        const size_t layerBytes = pitch * td.height;
        // Tightly packed RGBA8 or RGBA32Float, increasing layer or Z.
        std::vector<uint8_t> rgba(layerBytes * td.arrayLength * td.depth);
        require_binding(f.read(reinterpret_cast<char*>(rgba.data()),rgba.size()) && f.peek() == EOF,
                        "missing or invalid "+file.string());
        auto texture = [device newTextureWithDescriptor:td];
        require_binding(texture != nil, "cannot allocate "+file.string());
        for (NSUInteger layer = 0; layer < td.arrayLength; ++layer)
            [texture replaceRegion:MTLRegionMake3D(0,0,0,td.width,td.height,td.depth)
                       mipmapLevel:0 slice:layer withBytes:rgba.data()+layer*layerBytes
                       bytesPerRow:pitch bytesPerImage:td.depth > 1 ? layerBytes : 0];
        out.textures[i] = texture;
    }
    for (unsigned i = 0; i < plan.samplers.size(); ++i) {
        if (!plan.samplers[i]) continue;
        auto s = [MTLSamplerDescriptor new];
        s.minFilter = s.magFilter = MTLSamplerMinMagFilterNearest;
        s.sAddressMode = s.tAddressMode = MTLSamplerAddressModeClampToEdge;
        s.normalizedCoordinates = YES;
        if (std::any_of(plan.depth_inputs.begin(),plan.depth_inputs.end(),[](bool v){return v;}))
            s.compareFunction = MTLCompareFunctionLessEqual;
        out.samplers[i] = [device newSamplerStateWithDescriptor:s];
    }
    return out;
}
}
