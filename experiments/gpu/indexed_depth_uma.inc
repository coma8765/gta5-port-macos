// One D32 pass. The caller ends rendering before resolve and owns submission.
// A depth read returns a scalar float. Store its bits directly in shared memory.
struct IndexedDepthUma {
    id<MTLTexture> texture = nil;

    static float uniform_depth(Word width, Word height, std::span<const uint8_t> linear) {
        if (!width || !height || size_t(width)*height > SIZE_MAX/sizeof(float) ||
            linear.size() != size_t(width)*height*sizeof(float))
            fail("invalid_indexed_depth_extent");
        float value;
        std::memcpy(&value,linear.data(),sizeof(value));
        if (!(value >= 0 && value <= 1)) fail("invalid_indexed_depth_value");
        // Compare representations even for signed zero. No aligned input required.
        if (std::memcmp(linear.data(),linear.data()+sizeof(value),linear.size()-sizeof(value)))
            fail("nonuniform_indexed_depth");
        return value;
    }

    void prepare(id<MTLDevice> device, MTLRenderPassDescriptor* pass, Word width, Word height,
                 std::span<const uint8_t> linear_depth) {
        if (!device.hasUnifiedMemory) fail("indexed_uma_required");
        if (texture || !pass.depthAttachment || pass.depthAttachment.texture ||
            pass.depthAttachment.resolveTexture) fail("invalid_indexed_depth_pass");
        const float clear = uniform_depth(width,height,linear_depth);
        if (linear_depth.size() > device.maxBufferLength) fail("invalid_indexed_depth_extent");
        auto descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
            width:width height:height mipmapped:NO];
        descriptor.storageMode = MTLStorageModePrivate;
        descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        texture = [device newTextureWithDescriptor:descriptor];
        if (!texture) fail("indexed_depth_texture");
        pass.depthAttachment.texture = texture;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.clearDepth = clear;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        length = linear_depth.size();
    }

    void resolve(id<MTLDevice> device, id<MTLCommandBuffer> commands) {
        if (!texture || !commands || submitted || texture.device != device || commands.device != device ||
            texture.pixelFormat != MTLPixelFormatDepth32Float || texture.textureType != MTLTextureType2D ||
            texture.width*texture.height*sizeof(float) != length || commands.status > MTLCommandBufferStatusEnqueued)
            fail("invalid_indexed_depth_resolve");
        constexpr auto source = R"msl(
#include <metal_stdlib>
using namespace metal;
kernel void indexed_depth_bits(depth2d<float, access::read> depth [[texture(0)]],
                               device uint* bits [[buffer(0)]],
                               uint2 xy [[thread_position_in_grid]]) {
    bits[size_t(xy.y) * depth.get_width() + xy.x] = as_type<uint>(depth.read(xy));
}
)msl";
        auto options = [MTLCompileOptions new];
        if (@available(macOS 15, *)) options.mathMode = MTLMathModeSafe;
        else fail("indexed_math_mode_unavailable");
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source]
                                            options:options error:nil];
        auto function = [library newFunctionWithName:@"indexed_depth_bits"];
        if (!function) fail("indexed_depth_compile");
        pipeline = [device newComputePipelineStateWithFunction:function error:nil];
        if (!pipeline) fail("indexed_depth_pipeline");
        shared = [device newBufferWithLength:length options:MTLResourceStorageModeShared];
        if (!shared) fail("indexed_depth_buffer");
        auto encoder = [commands computeCommandEncoder];
        if (!encoder) fail("indexed_depth_encoder");
        [encoder setComputePipelineState:pipeline];
        [encoder setTexture:texture atIndex:0];
        [encoder setBuffer:shared offset:0 atIndex:0];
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

private:
    size_t length{};
    id<MTLBuffer> shared = nil;
    id<MTLComputePipelineState> pipeline = nil;
    id<MTLCommandBuffer> submitted = nil;
};
