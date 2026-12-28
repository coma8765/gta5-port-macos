#include "gpu/metal/compiled_sampling.hpp"
#include "../../experiments/gpu/shared_linear.hpp"
#include <sys/mman.h>

#include <cstdlib>
#include <stdexcept>
#include <string_view>

namespace {
using namespace ps5::gpu;

void check(bool valid, const char* message) {
    if (!valid) throw std::runtime_error(message);
}

constexpr std::array<Word,4> clamp_words{0x92,0xfff000,0x05000000,0};
constexpr std::array<Word,4> repeat_words{0,0xfff000,0x05500000,0};

void check_descriptors() {
    check(decode_compiled_sampler(clamp_words) == CompiledSampler::nearest_clamp, "nearest sampler");
    check(decode_compiled_sampler(repeat_words) == CompiledSampler::linear_repeat, "linear sampler");
    for (auto changed : {std::array<Word,4>{1,0xfff000,0x05500000,0},
                         std::array<Word,4>{0,0xfff000,0x05400000,0},
                         std::array<Word,4>{0,0xfff000,0x05500000,1}}) {
        bool rejected = false;
        try { (void)decode_compiled_sampler(changed, 42); }
        catch (const Error& error) {
            rejected = std::string_view(error.reason) == "unsupported_compiled_sampler" && error.offset == 42;
        }
        check(rejected, "unsupported sampler was accepted");
    }

    std::array<Word,8> image{};
    check(null_compiled_image(image), "zero descriptor");
    image = {0x20000,56u<<20,0,0x91b00fac,0,0x700000,0,0};
    check(!null_compiled_image(image), "real RGBA image classified as null");
    image[0] = 0;
    check(null_compiled_image(image), "zero address with image metadata");
    image[0] = 0x20000;
    image[3] = 1u<<28;
    check(null_compiled_image(image), "type-1 placeholder");
    image[3] = 2u<<28;
    check(!null_compiled_image(image), "reserved descriptor classified as null");
    image[1] = 0;
    image[3] = 9u<<28;
    check(null_compiled_image(image), "unset sampled format");
    image[3] = 15u<<28;
    check(!null_compiled_image(image), "unsupported multisample array classified as null");
    std::array<Word,6> sample{0x07230203,0x00010300,0,5,0,0x10057};
    check(supports_compiled_null_sampling(sample), "color sampling rejected");
    sample.back() = 0x10068; // OpImageQuerySize
    check(!supports_compiled_null_sampling(sample), "null image size query accepted");
    sample.back() = 0x10059; // OpImageSampleDrefImplicitLod
    check(!supports_compiled_null_sampling(sample), "null image depth compare accepted");
}

using Pixel = std::array<uint8_t,4>;
constexpr Pixel red{255,0,0,255}, green{0,255,0,255}, blue{0,0,255,255}, white{255,255,255,255};

std::array<Pixel,5> render(id<MTLDevice> device, id<MTLRenderPipelineState> pipeline, id<MTLTexture> source,
                           CompiledSampler mode) {
    auto sampler = metal::compiled_sampler(device, mode);
    auto output_desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                     width:5 height:1 mipmapped:NO];
    output_desc.storageMode = MTLStorageModeShared;
    output_desc.usage = MTLTextureUsageRenderTarget;
    auto output = [device newTextureWithDescriptor:output_desc];
    auto queue = [device newCommandQueue];
    auto commands = [queue commandBuffer];
    check(sampler && output && commands, "sampling resources");
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = output;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
    check(encoder, "sampling encoder");
    [encoder setRenderPipelineState:pipeline];
    [encoder setFragmentTexture:source atIndex:0];
    [encoder setFragmentSamplerState:sampler atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    check(commands.status == MTLCommandBufferStatusCompleted, "sampling GPU completion");
    std::array<Pixel,5> result{};
    [output getBytes:result.data() bytesPerRow:sizeof(result) fromRegion:MTLRegionMake2D(0,0,5,1) mipmapLevel:0];
    return result;
}

void shared_sampling(id<MTLDevice> device, id<MTLRenderPipelineState> pipeline) {
    if (!device.hasUnifiedMemory) return;
    constexpr size_t width = 64, height = 4, pitch = width * 4, length = height * pitch;
    const auto page = size_t(getpagesize());
    auto* base = static_cast<uint8_t*>(mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0));
    check(base != MAP_FAILED, "guest mapping");
    std::shared_ptr<const void> owner(base, [page](const void* p) { munmap(const_cast<void*>(p), page); });
    ps5::cpu::GpuLease lease{owner, 1, 0x100100, page, page, 256, length, base};
    ps5::live::SharedBufferRegistry registry(device);
    check(!shared_linear(device, registry, lease, width, height, pitch + 4), "invalid pitch admitted");
    auto bad = lease;
    bad.offset = page - 256;
    check(!shared_linear(device, registry, bad, width, height, pitch), "overrun admitted");
    bad.offset = 1;
    check(!shared_linear(device, registry, bad, width, height, pitch), "misaligned view admitted");

    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                 width:width height:height mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead;
    auto staged = [device newTextureWithDescriptor:desc];
    check(staged, "staged texture");
    // Mutate only after each synchronous draw retires. A fresh submission
    // must see the new contents without re-registering the allocation.
    for (unsigned frame = 0; frame < 2; ++frame) {
        for (size_t i = 0; i < length; ++i) lease.data()[i] = uint8_t(i + i / pitch + frame * 97);
        [staged replaceRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0 withBytes:lease.data() bytesPerRow:pitch];
        auto direct = shared_linear(device, registry, lease, width, height, pitch);
        check(direct.buffer.contents == base && direct.bufferOffset == lease.offset &&
              direct.bufferBytesPerRow == pitch, "wrong shared texture binding");
        for (auto mode : {CompiledSampler::nearest_clamp, CompiledSampler::linear_repeat})
            check(render(device, pipeline, direct, mode) == render(device, pipeline, staged, mode),
                  "staged and direct draws differ");
    }
    check(registry.registration_count() == 1, "duplicate shared texture registration");
}
}

int main() {
    check_descriptors();
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        const char* shader = R"(
#include <metal_stdlib>
using namespace metal;
vertex float4 vertex_main(uint i [[vertex_id]]) {
    constexpr float2 corners[] = {{-1,-1},{3,-1},{-1,3}};
    return float4(corners[i], 0, 1);
}
fragment float4 fragment_main(float4 position [[position]], texture2d<float> image [[texture(0)]],
                             sampler state [[sampler(0)]]) {
    constexpr float2 uv[] = {{-.25,.25},{0,.25},{.25,-.25},{.25,0},{1.25,.25}};
    return image.sample(state, uv[uint(position.x)]);
}
)";
        NSError* error = nil;
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:shader] options:nil error:&error];
        check(library, "sampling shader compile");
        auto desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [library newFunctionWithName:@"vertex_main"];
        desc.fragmentFunction = [library newFunctionWithName:@"fragment_main"];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        auto pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        check(pipeline, "sampling pipeline");
        shared_sampling(device, pipeline);
        auto texture_desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                         width:2 height:2 mipmapped:NO];
        texture_desc.storageMode = MTLStorageModeShared;
        texture_desc.usage = MTLTextureUsageShaderRead;
        auto source = [device newTextureWithDescriptor:texture_desc];
        auto null_source = metal::compiled_null_texture(device);
        check(source && null_source, "sampled textures");
        const std::array<Pixel,4> texels{red,blue,green,white};
        [source replaceRegion:MTLRegionMake2D(0,0,2,2) mipmapLevel:0 withBytes:texels.data() bytesPerRow:8];

        const auto clamp = decode_compiled_sampler(clamp_words);
        const auto repeat = decode_compiled_sampler(repeat_words);
        check(render(device, pipeline, source, clamp) == std::array<Pixel,5>{red,red,red,red,blue},
              "nearest clamp sampled the wrong texels");
        const auto wrapped = render(device, pipeline, source, repeat);
        const std::array<Pixel,5> expected{blue,Pixel{128,0,128,255},green,Pixel{128,128,0,255},red};
        for (size_t i = 0; i < wrapped.size(); ++i)
            for (size_t channel = 0; channel < wrapped[i].size(); ++channel)
                check(std::abs(int(wrapped[i][channel]) - expected[i][channel]) <= 1,
                      "linear repeat sampled the wrong texels");
        for (auto mode : {clamp, repeat})
            check(render(device, pipeline, null_source, mode) == std::array<Pixel,5>{},
                  "null image sampling returned nonzero color or alpha");
    }
}
