#import <Metal/Metal.h>
#include "compute_metal.hpp"
#include "gpu/shader/rdna.hpp"

#include <algorithm>
#include <cstring>
#include <iostream>

using namespace ps5::gpu;

static int failure(const char* stage, NSError* error = nil) {
    std::cerr << stage << (error ? error.localizedDescription.UTF8String : "") << '\n';
    return 1;
}

struct ComputeRenderer::Resources {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;

    // One device and translator revision per session. Each ABI fixes its
    // entry point and layout. Keep an owned copy of all validated words,
    // never pointers into a capture or its runtime resource contents.
    enum class Abi { generated, rdna, texture };
    struct Entry {
        Abi abi{};
        std::vector<Word> code;
        id<MTLLibrary> library;
        id<MTLComputePipelineState> pipeline;
    };
    std::array<Entry, 4> cache{};
    unsigned compilations{};

    id<MTLComputePipelineState> prepare(Abi abi, std::span<const Word> code,
                                       std::size_t lanes, auto emit) {
        auto validate = [&](id<MTLComputePipelineState> pipeline) {
            if (abi != Abi::generated && lanes > pipeline.maxTotalThreadsPerThreadgroup)
                throw Error{"unsupported_workgroup_size", 0, 0, 0, "resource"};
            return pipeline;
        };
        for (auto& entry : cache)
            if (entry.pipeline && entry.abi == abi && std::ranges::equal(entry.code, code))
                return validate(entry.pipeline);

        const auto source = emit();
        NSError* error = nil;
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source.c_str()]
                                            options:nil error:&error];
        if (!library) {
            failure("compute_compile ", error);
            return nil;
        }
        NSString* name = abi == Abi::rdna ? @"rdna_main" : @"xor_store";
        auto function = [library newFunctionWithName:name];
        if (!function) {
            failure("compute_entry");
            return nil;
        }
        auto pipeline = [device newComputePipelineStateWithFunction:function error:&error];
        if (!pipeline) {
            failure("compute_pipeline ", error);
            return nil;
        }
        // Rejected groups must not evict valid entries. In-flight command
        // buffers retain their pipelines independently of this cache.
        validate(pipeline);
        cache[compilations % cache.size()] = {
            abi, std::vector<Word>(code.begin(), code.end()), library, pipeline};
        ++compilations;
        return pipeline;
    }

    int execute(Abi abi, std::span<const Word> code, std::span<const Word> input,
                std::span<Word> output, auto emit) {
        const std::size_t limit = abi == Abi::rdna ? 1024 : 1048576;
        if (input.empty() || input.size() > limit || output.size() != input.size())
            throw Error{"invalid_compute_buffers", 0, 0, 0, "resource"};

        @autoreleasepool {
            if (!device) device = MTLCreateSystemDefaultDevice();
            if (!device) {
                std::cerr << "no_metal_device\n";
                return 77;
            }
            if (!queue) queue = [device newCommandQueue];
            if (!queue) return failure("compute_queue");
            auto pipeline = prepare(abi, code, input.size(), emit);
            if (!pipeline) return 1;

            auto src = [device newBufferWithBytes:input.data() length:input.size_bytes()
                                            options:MTLResourceStorageModeShared];
            auto dst = [device newBufferWithLength:output.size_bytes()
                                             options:MTLResourceStorageModeShared];
            if (!src || !dst) return failure("compute_buffers");

            auto commands = [queue commandBuffer];
            auto encoder = [commands computeCommandEncoder];
            if (!encoder) return failure("compute_encoder");
            [encoder setComputePipelineState:pipeline];
            [encoder setBuffer:src offset:0 atIndex:0];
            [encoder setBuffer:dst offset:0 atIndex:1];
            // Exact grid on Apple Silicon. No padded lanes may touch the buffers.
            // RDNA v0 is local x. It matches grid x only for a single group.
            const auto width = abi == Abi::rdna ? input.size() :
                std::min<NSUInteger>(input.size(), pipeline.threadExecutionWidth);
            [encoder dispatchThreads:MTLSizeMake(input.size(), 1, 1)
               threadsPerThreadgroup:MTLSizeMake(width, 1, 1)];
            [encoder endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            if (commands.status != MTLCommandBufferStatusCompleted)
                return failure("compute_execution ", commands.error);
            std::memcpy(output.data(), dst.contents, output.size_bytes());
            return 0;
        }
    }
};

ComputeRenderer::ComputeRenderer() : resources(std::make_unique<Resources>()) {}
ComputeRenderer::~ComputeRenderer() = default;
unsigned ComputeRenderer::compilations() const { return resources->compilations; }

int ComputeRenderer::run(std::span<const Word> code, std::span<const Word> input,
                         std::span<Word> output) {
    const auto program = decode_compute(code);
    return resources->execute(Resources::Abi::generated, code, input, output,
                              [&] { return emit_compute(program); });
}

int ComputeRenderer::run_rdna(std::span<const Word> code, std::span<const Word> input,
                              std::span<Word> output) {
    const auto program = decode_rdna(code);
    return resources->execute(Resources::Abi::rdna, code, input, output,
                              [&] { return emit_rdna(program); });
}

int MixedEncoder::compute(ComputeRenderer& renderer, id<MTLCommandBuffer> commands,
                          const MixedDraw& work, ComputeProgram program, id<MTLTexture> output) {
    auto& r = *renderer.resources;
    r.device = commands.device;
    // The generated store is a packed little-endian RGBA8 dword. This
    // specialization writes the four texels directly into the sampled view.
    auto pipeline = r.prepare(ComputeRenderer::Resources::Abi::texture, work.code,
                              work.source.size(), [&] {
        return R"(#include <metal_stdlib>
using namespace metal;
kernel void xor_store(constant uint* src [[buffer(0)]],
                      texture2d<float, access::write> dst [[texture(0)]],
                      uint x [[thread_position_in_grid]]) {
    uint rgba = src[x] ^ )" + std::to_string(program.mask) + R"(u;
    dst.write(float4(as_type<uchar4>(rgba)) / 255.0f, uint2(x & 1u, x >> 1));
}
)";
    });
    if (!pipeline) return 1;
    auto encoder = [commands computeCommandEncoder];
    if (!encoder) return failure("mixed_compute_encoder");
    [encoder setComputePipelineState:pipeline];
    [encoder setBytes:work.source.data() length:sizeof(work.source) atIndex:0];
    [encoder setTexture:output atIndex:0];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(work.source.size(), 1, 1)];
    [encoder endEncoding];
    return 0;
}
