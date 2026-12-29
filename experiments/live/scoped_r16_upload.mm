#include "scoped_r16_upload.hpp"
#include "gpu/metal/ordered_passes.hpp"
#include <cstring>
#include <stdexcept>

namespace ps5::runtime::live_profile {
namespace {
struct R16UploadPipeline : gpu::metal::ColorQueue {
    id<MTLComputePipelineState> pipeline;
    R16UploadPipeline() {
        prepare_queue();
        if (!device.hasUnifiedMemory || !queue) throw std::runtime_error("r16_upload_uma_unavailable");
        constexpr auto code=R"metal(
#include <metal_stdlib>
using namespace metal;
struct Grid { uint width, height, depth; };
kernel void upload_r16(constant Grid& grid [[buffer(0)]],
                       device const ushort* dense [[buffer(1)]],
                       device ushort* tiled [[buffer(2)]],
                       uint3 p [[thread_position_in_grid]]) {
    if (p.x>=grid.width || p.y>=grid.height || p.z>=grid.depth) return;
    // ScopedR16Upload::offset in units of 16-bit texels.
    uint within=(p.x&1)|((p.z&1)<<1)|((p.y&1)<<2);
    for (uint i=1;i<=4;++i) {
        uint triple=((p.z>>i)&1)|(((p.y>>i)&1)<<1)|(((p.x>>i)&1)<<2);
        within|=triple<<(3*i);
    }
    uint row=(p.z/32)*((grid.height+31)/32)+p.y/32;
    uint block=row*((grid.width+31)/32)+p.x/32;
    tiled[block*32768+within]=dense[(p.z*grid.height+p.y)*grid.width+p.x];
}
)metal";
        auto library=[device newLibraryWithSource:[NSString stringWithUTF8String:code]
                                          options:nil error:nil];
        auto kernel=[library newFunctionWithName:@"upload_r16"];
        if (!kernel) throw std::runtime_error("r16_upload_shader_failed");
        pipeline=[device newComputePipelineStateWithFunction:kernel error:nil];
        if (!pipeline || pipeline.maxTotalThreadsPerThreadgroup<64)
            throw std::runtime_error("r16_upload_pipeline_failed");
    }
};
}

void metal_r16_upload(size_t offset, const ScopedR16Upload& plan,
                      std::span<const uint8_t> dense, std::span<uint8_t> existing) {
    const auto a=reinterpret_cast<uintptr_t>(dense.data());
    const auto b=reinterpret_cast<uintptr_t>(existing.data());
    if (dense.size()!=plan.source.bytes || existing.size()!=plan.target.bytes ||
        (a<=b ? b-a<dense.size() : a-b<existing.size()))
        throw gpu::Error{"invalid_r16_upload_storage",offset};
    @autoreleasepool {
        static const R16UploadPipeline p;
        auto buffer=[&](auto bytes) {
            auto b=[p.device newBufferWithBytes:bytes.data() length:bytes.size_bytes()
                                       options:MTLResourceStorageModeShared];
            if (!b) throw std::runtime_error("r16_upload_allocation_failed");
            return b;
        };
        // Initialize every physical byte from the journal snapshot. Only
        // active texels are overwritten, and failures leave the snapshot intact.
        auto input=buffer(dense), output=buffer(existing);
        auto commands=[p.queue commandBuffer];
        auto encoder=[commands computeCommandEncoder];
        if (!encoder) throw std::runtime_error("r16_upload_encoder_failed");
        const uint32_t grid[]{plan.width,plan.height,plan.depth};
        [encoder setComputePipelineState:p.pipeline];
        [encoder setBytes:grid length:sizeof(grid) atIndex:0];
        [encoder setBuffer:input offset:0 atIndex:1];
        [encoder setBuffer:output offset:0 atIndex:2];
        [encoder dispatchThreadgroups:MTLSizeMake((plan.width+7)/8,(plan.height+7)/8,plan.depth)
                  threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status!=MTLCommandBufferStatusCompleted)
            throw std::runtime_error("r16_upload_execution_failed");
        std::memcpy(existing.data(),output.contents,existing.size());
    }
}
}
