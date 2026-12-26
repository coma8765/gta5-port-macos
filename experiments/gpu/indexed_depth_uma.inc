// One D16, D32 or packed D32/S8 pass. The caller ends rendering before resolve and owns submission.
// A depth read returns a scalar float. D16 resolves to a UNORM code, D32 to its raw bits.
#include "indexed_depth_load.inc"

struct IndexedDepthUma {
    id<MTLTexture> texture = nil;

    static float check_depth(Word width, Word height, std::span<const uint8_t> linear, bool& restore) {
        if (!width || !height || size_t(width)*height > SIZE_MAX/sizeof(float) ||
            linear.size() != size_t(width)*height*sizeof(float))
            fail("invalid_indexed_depth_extent");
        float value;
        std::memcpy(&value,linear.data(),sizeof(value));
        if (!(value >= 0 && value <= 1)) fail("invalid_indexed_depth_value");
        // Compare representations even for signed zero. No aligned input required.
        restore = std::memcmp(linear.data(),linear.data()+sizeof(value),linear.size()-sizeof(value)) != 0;
        if (restore) {
            for (size_t i=sizeof(float); i<linear.size(); i+=sizeof(float)) {
                float z;
                std::memcpy(&z,linear.data()+i,sizeof(z));
                if (!(z >= 0 && z <= 1)) fail("invalid_indexed_depth_value");
            }
        }
        return value;
    }

    void prepare(id<MTLDevice> device, MTLRenderPassDescriptor* pass, Word width, Word height,
                 std::span<const uint8_t> linear_depth,
                 std::span<const uint8_t> linear_stencil = {}, id<MTLCommandBuffer> commands = nil,
                 bool z16 = false) {
        if (!device.hasUnifiedMemory) fail("indexed_uma_required");
        if (texture || !pass.depthAttachment || pass.depthAttachment.texture ||
            pass.depthAttachment.resolveTexture) fail("invalid_indexed_depth_pass");
        bool restore = false;
        if (linear_depth.size() > device.maxBufferLength) fail("invalid_indexed_depth_extent");
        const bool packed = !linear_stencil.empty();
        std::vector<float> normalized;
        auto rows = linear_depth;
        if (z16) {
            if (packed || pass.stencilAttachment.texture || pass.stencilAttachment.resolveTexture)
                fail("invalid_indexed_stencil_pass");
            const auto count = size_t(width)*height;
            if (!width || !height || count > device.maxBufferLength/sizeof(float) ||
                linear_depth.size() != count*sizeof(uint16_t))
                fail("invalid_indexed_depth_extent");
            // restore_rows accepts float depth. Carry all 16 bits through
            // normalization, including values on either side of one half.
            normalized.resize(count);
            for (size_t i=0; i<count; ++i) {
                uint16_t code;
                std::memcpy(&code,linear_depth.data()+i*sizeof(code),sizeof(code));
                normalized[i] = float(code)/65535.0f;
            }
            rows = {reinterpret_cast<const uint8_t*>(normalized.data()),count*sizeof(float)};
        }
        const float clear = check_depth(width,height,rows,restore);
        if (restore && !commands) fail("nonuniform_indexed_depth");
        // A Depth16Unorm attachment clear can truncate interior codes
        // (e.g. 32769 to 32768) even with double-precision clearDepth.
        // Restore these through fragment depth, as for nonuniform rows.
        if (z16 && clear > 0 && clear < 1) {
            if (!commands) fail("indexed_depth_restore_commands");
            restore = true;
        }
        if (packed) {
            if (!pass.stencilAttachment || pass.stencilAttachment.texture || pass.stencilAttachment.resolveTexture)
                fail("invalid_indexed_stencil_pass");
            if (linear_stencil.size() != size_t(width)*height)
                fail("invalid_indexed_stencil_extent");
            if (std::memcmp(linear_stencil.data(),linear_stencil.data()+1,linear_stencil.size()-1)) {
                if (!commands) fail("nonuniform_indexed_stencil");
                restore = true;
            }
        }
        const auto format = z16 ? MTLPixelFormatDepth16Unorm :
                            packed ? MTLPixelFormatDepth32Float_Stencil8 : MTLPixelFormatDepth32Float;
        auto descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
            width:width height:height mipmapped:NO];
        descriptor.storageMode = MTLStorageModePrivate;
        descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        if (packed) descriptor.usage |= MTLTextureUsagePixelFormatView;
        texture = [device newTextureWithDescriptor:descriptor];
        if (!texture) fail("indexed_depth_texture");
        if (restore) restore_rows(commands,texture,rows,linear_stencil);
        if (packed) {
            stencil = [texture newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8];
            if (!stencil) fail("indexed_stencil_view");
            pass.stencilAttachment.texture = texture;
            pass.stencilAttachment.loadAction = restore ? MTLLoadActionLoad : MTLLoadActionClear;
            pass.stencilAttachment.clearStencil = linear_stencil.front();
            pass.stencilAttachment.storeAction = MTLStoreActionStore;
        }
        pass.depthAttachment.texture = texture;
        pass.depthAttachment.loadAction = restore ? MTLLoadActionLoad : MTLLoadActionClear;
        pass.depthAttachment.clearDepth = clear;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        length = linear_depth.size();
        unorm16 = z16;
    }

    void resolve(id<MTLDevice> device, id<MTLCommandBuffer> commands) {
        const auto format = unorm16 ? MTLPixelFormatDepth16Unorm :
                            stencil ? MTLPixelFormatDepth32Float_Stencil8 : MTLPixelFormatDepth32Float;
        if (!texture || !commands || submitted || texture.device != device || commands.device != device ||
            texture.pixelFormat != format || texture.textureType != MTLTextureType2D ||
            texture.width*texture.height*(unorm16 ? sizeof(uint16_t) : sizeof(float)) != length ||
            commands.status > MTLCommandBufferStatusEnqueued)
            fail("invalid_indexed_depth_resolve");
        constexpr auto source = R"msl(
#include <metal_stdlib>
using namespace metal;
kernel void indexed_depth_unorm16(depth2d<float, access::read> depth [[texture(0)]],
                                    device ushort* codes [[buffer(0)]],
                                    uint2 xy [[thread_position_in_grid]]) {
    codes[size_t(xy.y) * depth.get_width() + xy.x] = ushort(round(depth.read(xy) * 65535.0f));
}
kernel void indexed_depth_bits(depth2d<float, access::read> depth [[texture(0)]],
                               device uint* bits [[buffer(0)]],
                               uint2 xy [[thread_position_in_grid]]) {
    bits[size_t(xy.y) * depth.get_width() + xy.x] = as_type<uint>(depth.read(xy));
}
kernel void indexed_depth_stencil_bits(depth2d<float, access::read> depth [[texture(0)]],
                                       texture2d<uint, access::read> stencil [[texture(1)]],
                                       device uint* bits [[buffer(0)]],
                                       device uchar* values [[buffer(1)]],
                                       uint2 xy [[thread_position_in_grid]]) {
    const size_t i = size_t(xy.y) * depth.get_width() + xy.x;
    bits[i] = as_type<uint>(depth.read(xy));
    values[i] = uchar(stencil.read(xy).r);
}
)msl";
        auto options = [MTLCompileOptions new];
        if (@available(macOS 15, *)) options.mathMode = MTLMathModeSafe;
        else fail("indexed_math_mode_unavailable");
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source]
                                            options:options error:nil];
        auto function = [library newFunctionWithName:(unorm16 ? @"indexed_depth_unorm16" :
                                                      stencil ? @"indexed_depth_stencil_bits" : @"indexed_depth_bits")];
        if (!function) fail("indexed_depth_compile");
        pipeline = [device newComputePipelineStateWithFunction:function error:nil];
        if (!pipeline) fail("indexed_depth_pipeline");
        shared = [device newBufferWithLength:length options:MTLResourceStorageModeShared];
        if (!shared) fail("indexed_depth_buffer");
        if (stencil) {
            shared_stencil = [device newBufferWithLength:length/sizeof(float) options:MTLResourceStorageModeShared];
            if (!shared_stencil) fail("indexed_stencil_buffer");
        }
        auto encoder = [commands computeCommandEncoder];
        if (!encoder) fail("indexed_depth_encoder");
        [encoder setComputePipelineState:pipeline];
        [encoder setTexture:texture atIndex:0];
        [encoder setBuffer:shared offset:0 atIndex:0];
        if (stencil) {
            [encoder setTexture:stencil atIndex:1];
            [encoder setBuffer:shared_stencil offset:0 atIndex:1];
        }
        [encoder dispatchThreads:MTLSizeMake(texture.width,texture.height,1)
           threadsPerThreadgroup:MTLSizeMake(pipeline.threadExecutionWidth,1,1)];
        [encoder endEncoding];
        submitted = commands;
    }

    std::vector<uint8_t> pixels() {
        if (submitted.status != MTLCommandBufferStatusCompleted || !shared.contents)
            fail("indexed_depth_incomplete");
        const auto* bytes = static_cast<const uint8_t*>(shared.contents);
        return {bytes,bytes+length};
    }

    std::vector<uint8_t> stencil_pixels() {
        if (submitted.status != MTLCommandBufferStatusCompleted) fail("indexed_depth_incomplete");
        if (!stencil) return {};
        if (!shared_stencil.contents) fail("indexed_stencil_incomplete");
        const auto* bytes = static_cast<const uint8_t*>(shared_stencil.contents);
        return {bytes,bytes+length/sizeof(float)};
    }

private:
    id<MTLTexture> stencil = nil;
    id<MTLBuffer> shared_stencil = nil;
    size_t length{};
    bool unorm16{};
    id<MTLBuffer> shared = nil;
    id<MTLComputePipelineState> pipeline = nil;
    id<MTLCommandBuffer> submitted = nil;
};
