#import <Metal/Metal.h>
#include "compute.hpp"
#include "gpu/shader/compute.hpp"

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

    // Device, stage, layout, entry point and translator are fixed for this
    // session. The validated literal is the only varying compilation input.
    struct Entry {
        Word mask{};
        id<MTLLibrary> library;
        id<MTLComputePipelineState> pipeline;
    };
    std::array<Entry, 4> cache{};
    unsigned compilations{};

    id<MTLComputePipelineState> prepare(ComputeProgram program) {
        for (auto& entry : cache)
            if (entry.pipeline && entry.mask == program.mask) return entry.pipeline;

        const auto source = emit_compute(program);
        NSError* error = nil;
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source.c_str()]
                                            options:nil error:&error];
        if (!library) {
            failure("compute_compile ", error);
            return nil;
        }
        auto function = [library newFunctionWithName:@"xor_store"];
        if (!function) {
            failure("compute_entry");
            return nil;
        }
        auto pipeline = [device newComputePipelineStateWithFunction:function error:&error];
        if (!pipeline) {
            failure("compute_pipeline ", error);
            return nil;
        }
        // All prior submissions have completed. Replace only on success.
        cache[compilations % cache.size()] = {program.mask, library, pipeline};
        ++compilations;
        return pipeline;
    }
};

ComputeRenderer::ComputeRenderer() : resources(std::make_unique<Resources>()) {}
ComputeRenderer::~ComputeRenderer() = default;
unsigned ComputeRenderer::compilations() const { return resources->compilations; }

int ComputeRenderer::run(std::span<const Word> code, std::span<const Word> input,
                         std::span<Word> output) {
    const auto program = decode_compute(code);
    if (input.empty() || input.size() > 1048576 || output.size() != input.size())
        throw Error{"invalid_compute_buffers", 0, 0, 0, "resource"};

    @autoreleasepool {
        auto& r = *resources;
        if (!r.device) r.device = MTLCreateSystemDefaultDevice();
        if (!r.device) {
            std::cerr << "no_metal_device\n";
            return 77;
        }
        if (!r.queue) r.queue = [r.device newCommandQueue];
        if (!r.queue) return failure("compute_queue");
        auto pipeline = r.prepare(program);
        if (!pipeline) return 1;

        auto src = [r.device newBufferWithBytes:input.data() length:input.size_bytes()
                                        options:MTLResourceStorageModeShared];
        auto dst = [r.device newBufferWithLength:output.size_bytes()
                                         options:MTLResourceStorageModeShared];
        if (!src || !dst) return failure("compute_buffers");

        auto commands = [r.queue commandBuffer];
        auto encoder = [commands computeCommandEncoder];
        if (!encoder) return failure("compute_encoder");
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:src offset:0 atIndex:0];
        [encoder setBuffer:dst offset:0 atIndex:1];
        // Exact grid on Apple Silicon. No padded lanes may touch the buffers.
        auto width = std::min<NSUInteger>(input.size(), pipeline.threadExecutionWidth);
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
