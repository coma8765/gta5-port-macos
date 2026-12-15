#include "compute_metal.hpp"
#include <iostream>

using namespace ps5::gpu;

struct MixedRenderer::Resources {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    ComputeRenderer compute;
    MetalRenderer graphics;
    struct Slot {
        id<MTLTexture> texture, target;
        id<MTLCommandBuffer> commands;
    };
    std::array<Slot, 2> slots{};
    std::size_t first{}, pending{};

    id<MTLTexture> texture(unsigned size, MTLTextureUsage usage, MTLStorageMode mode) {
        auto d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                            width:size height:size mipmapped:NO];
        d.storageMode = mode;
        d.usage = usage;
        return [device newTextureWithDescriptor:d];
    }
};

MixedRenderer::MixedRenderer() : resources(std::make_unique<Resources>()) {}
MixedRenderer::~MixedRenderer() {
    // No asynchronous block holds the session or a caller's output pointer.
    @autoreleasepool {
        for (auto& slot : resources->slots)
            if (slot.commands) [slot.commands waitUntilCompleted];
    }
}
unsigned MixedRenderer::compilations() const { return resources->compute.compilations(); }
unsigned MixedRenderer::pipelines() const { return resources->graphics.pipelines(); }

int MixedRenderer::submit(const SubmissionCapture& capture) {
    auto& r = *resources;
    if (r.pending == r.slots.size()) throw Error{"mixed_queue_full", 0, 0, 0, "queue"};
    const auto work = decode_mixed(capture);
    const auto program = decode_compute(work.code);

    @autoreleasepool {
        if (!r.device) r.device = MTLCreateSystemDefaultDevice();
        if (!r.device) {
            std::cerr << "no_metal_device\n";
            return 77;
        }
        if (!r.queue) r.queue = [r.device newCommandQueue];
        auto& slot = r.slots[(r.first + r.pending) % r.slots.size()];
        if (!slot.texture)
            slot.texture = r.texture(2, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead,
                                     MTLStorageModePrivate);
        if (!slot.target)
            slot.target = r.texture(readback_side, MTLTextureUsageRenderTarget, MTLStorageModeShared);
        auto commands = [r.queue commandBuffer];
        if (!commands || !slot.texture || !slot.target) {
            std::cerr << "mixed_resources\n";
            return 1;
        }
        if (int rc = MixedEncoder::compute(r.compute, commands, work, program, slot.texture)) return rc;
        if (int rc = MixedEncoder::draw(r.graphics, commands, work, slot.texture, slot.target)) return rc;
        [commands commit];
        slot.commands = commands;
        ++r.pending;
        return 0;
    }
}

bool MixedRenderer::ready() const {
    const auto& r = *resources;
    if (!r.pending) return false;
    const auto status = r.slots[r.first].commands.status;
    return status == MTLCommandBufferStatusCompleted || status == MTLCommandBufferStatusError;
}

int MixedRenderer::finish(Readback& output, double* gpu_ms) {
    auto& r = *resources;
    if (!r.pending) throw Error{"mixed_queue_empty", 0, 0, 0, "queue"};
    @autoreleasepool {
        auto& slot = r.slots[r.first];
        auto commands = slot.commands;
        [commands waitUntilCompleted];
        slot.commands = nil;
        --r.pending;
        r.first = (r.first + 1) % r.slots.size();
        if (commands.status != MTLCommandBufferStatusCompleted) {
            std::cerr << "mixed_execution";
            if (commands.error) std::cerr << ' ' << commands.error.localizedDescription.UTF8String;
            std::cerr << '\n';
            return 1;
        }
        [slot.target getBytes:output.data() bytesPerRow:readback_side * 4
                   fromRegion:MTLRegionMake2D(0, 0, readback_side, readback_side) mipmapLevel:0];
        if (gpu_ms) *gpu_ms = (commands.GPUEndTime - commands.GPUStartTime) * 1000;
        return 0;
    }
}
