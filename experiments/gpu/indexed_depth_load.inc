// Depth textures are private on Apple GPUs. Restore an existing attachment
// from shared rows in a preceding render encoder on the same command buffer.
// Fragment stencil export feeds Replace, preserving all eight guest bits.
static void restore_rows(id<MTLCommandBuffer> commands, id<MTLTexture> target,
                         std::span<const uint8_t> depth, std::span<const uint8_t> stencil) {
    auto device = target.device;
    if (commands.device != device || commands.status > MTLCommandBufferStatusEnqueued)
        fail("invalid_indexed_depth_commands");
    constexpr auto source = R"msl(
#include <metal_stdlib>
using namespace metal;
vertex float4 restore_vertex(uint id [[vertex_id]]) {
    return float4(id == 1 ? 3.f : -1.f, id == 2 ? 3.f : -1.f, 0.f, 1.f);
}
struct Depth { float z [[depth(any)]]; };
struct Packed { float z [[depth(any)]]; uint s [[stencil]]; };
fragment Depth restore_depth(float4 p [[position]], device const float* z [[buffer(0)]],
                             constant uint& width [[buffer(1)]]) {
    return Depth{z[size_t(p.y)*width + uint(p.x)]};
}
fragment Packed restore_packed(float4 p [[position]], device const float* z [[buffer(0)]],
                               constant uint& width [[buffer(1)]], device const uchar* s [[buffer(2)]]) {
    const size_t i = size_t(p.y)*width + uint(p.x);
    return Packed{z[i], uint(s[i])};
}
)msl";
    auto options = [MTLCompileOptions new];
    if (@available(macOS 15, *)) options.mathMode = MTLMathModeSafe;
    else fail("indexed_math_mode_unavailable");
    auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source] options:options error:nil];
    if (!library) fail("indexed_depth_load_compile");
    auto pipeline = [MTLRenderPipelineDescriptor new];
    pipeline.vertexFunction = [library newFunctionWithName:@"restore_vertex"];
    pipeline.fragmentFunction = [library newFunctionWithName:(stencil.empty() ? @"restore_depth" : @"restore_packed")];
    pipeline.depthAttachmentPixelFormat = target.pixelFormat;
    auto tests = [MTLDepthStencilDescriptor new];
    tests.depthCompareFunction = MTLCompareFunctionAlways;
    tests.depthWriteEnabled = YES;
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.depthAttachment.texture = target;
    pass.depthAttachment.loadAction = MTLLoadActionDontCare;
    pass.depthAttachment.storeAction = MTLStoreActionStore;
    id<MTLBuffer> s = nil;
    if (!stencil.empty()) {
        pipeline.stencilAttachmentPixelFormat = target.pixelFormat;
        auto face = [MTLStencilDescriptor new];
        face.stencilCompareFunction = MTLCompareFunctionAlways;
        face.depthStencilPassOperation = MTLStencilOperationReplace;
        tests.frontFaceStencil = face;
        tests.backFaceStencil = face;
        pass.stencilAttachment.texture = target;
        pass.stencilAttachment.loadAction = MTLLoadActionDontCare;
        pass.stencilAttachment.storeAction = MTLStoreActionStore;
        s = [device newBufferWithBytes:stencil.data() length:stencil.size() options:MTLResourceStorageModeShared];
        if (!s) fail("indexed_stencil_load_buffer");
    }
    auto state = [device newDepthStencilStateWithDescriptor:tests];
    auto pso = [device newRenderPipelineStateWithDescriptor:pipeline error:nil];
    if (!state || !pso) fail("indexed_depth_load_pipeline");
    auto z = [device newBufferWithBytes:depth.data() length:depth.size() options:MTLResourceStorageModeShared];
    if (!z) fail("indexed_depth_load_buffer");
    auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (!encoder) fail("indexed_depth_load_encoder");
    const Word width = Word(target.width);
    [encoder setRenderPipelineState:pso];
    [encoder setDepthStencilState:state];
    [encoder setFragmentBuffer:z offset:0 atIndex:0];
    [encoder setFragmentBytes:&width length:sizeof(width) atIndex:1];
    if (s) [encoder setFragmentBuffer:s offset:0 atIndex:2];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
}
