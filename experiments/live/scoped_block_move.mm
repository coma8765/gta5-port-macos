#include "scoped_block_move.hpp"
#include "gpu/metal/ordered_passes.hpp"
#include <stdexcept>

namespace ps5::runtime::live_profile {
namespace {
struct BlockMovePipeline : gpu::metal::ColorQueue {
    id<MTLComputePipelineState> pipeline;
    BlockMovePipeline() {
        prepare_queue();
        if (!device.hasUnifiedMemory || !queue) throw std::runtime_error("block_move_uma_unavailable");
        constexpr auto code=R"metal(
#include <metal_stdlib>
using namespace metal;
struct Grid { uint width, first, count; };
kernel void move_blocks(constant Grid& grid [[buffer(0)]],
                        device const uint* table [[buffer(1)]],
                        device const uint4* source [[buffer(2)]],
                        device uint4* output [[buffer(3)]],
                        uint tid [[thread_position_in_grid]]) {
    if (tid>=grid.count) return;
    uint index=grid.first+tid;
    uint block=index/grid.width;
    uint dest=table[block]*grid.width+(index%grid.width);
    output[dest]=source[index];
}
)metal";
        auto library=[device newLibraryWithSource:[NSString stringWithUTF8String:code]
                                          options:nil error:nil];
        auto kernel=[library newFunctionWithName:@"move_blocks"];
        if (!kernel) throw std::runtime_error("block_move_shader_failed");
        pipeline=[device newComputePipelineStateWithFunction:kernel error:nil];
        if (!pipeline || pipeline.maxTotalThreadsPerThreadgroup<64)
            throw std::runtime_error("block_move_pipeline_failed");
    }
};
}

void metal_block_move(size_t offset, uint32_t lanes, std::span<const uint32_t,4> cb,
                      std::span<const uint32_t> table,
                      std::span<const uint8_t> source, std::span<uint8_t> output) {
    const auto grid=block_move_grid(offset,lanes,cb,table,source.size()/16,output.size()/16);
    if (!grid.count) return;
    @autoreleasepool {
        static const BlockMovePipeline p;
        auto buffer=[&](auto data) {
            auto b=[p.device newBufferWithBytes:data.data() length:data.size_bytes()
                                       options:MTLResourceStorageModeShared];
            if (!b) throw std::runtime_error("block_move_allocation_failed");
            return b;
        };
        auto indices=buffer(table), input=buffer(source), result=buffer(output);
        auto commands=[p.queue commandBuffer];
        auto encoder=[commands computeCommandEncoder];
        if (!encoder) throw std::runtime_error("block_move_encoder_failed");
        [encoder setComputePipelineState:p.pipeline];
        [encoder setBytes:&grid length:sizeof(grid) atIndex:0];
        [encoder setBuffer:indices offset:0 atIndex:1];
        [encoder setBuffer:input offset:0 atIndex:2];
        [encoder setBuffer:result offset:0 atIndex:3];
        [encoder dispatchThreadgroups:MTLSizeMake((grid.count+63)/64,1,1)
                  threadsPerThreadgroup:MTLSizeMake(64,1,1)];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status!=MTLCommandBufferStatusCompleted)
            throw std::runtime_error("block_move_execution_failed");
        std::memcpy(output.data(),result.contents,output.size());
    }
}
}
