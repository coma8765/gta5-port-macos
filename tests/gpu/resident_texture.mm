#import <Foundation/Foundation.h>
#include "resident_texture.hpp"

#include <algorithm>
#include <iostream>
#include <stdexcept>

using namespace ps5::gpu;

namespace {
constexpr Address base = 0x10000000;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

void reject(auto operation) {
    try {
        operation();
    } catch (const Error&) {
        return;
    }
    throw std::runtime_error("invalid resident operation accepted");
}

id<MTLTexture> make_texture(id<MTLDevice> device, TiledSurface shape, bool mipmaps = false, unsigned slices = 1) {
    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:metal::metal_tiled_format(shape.format)
                    width:shape.width height:shape.height mipmapped:mipmaps];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    if (slices > 1) {
        desc.textureType = MTLTextureType2DArray;
        desc.arrayLength = slices;
    }
    auto image = [device newTextureWithDescriptor:desc];
    check(image != nil, "texture allocation");
    return image;
}

void finish(id<MTLCommandBuffer> work, id<MTLBlitCommandEncoder> blit) {
    [blit endEncoding];
    [work commit];
    [work waitUntilCompleted];
    check(work.status == MTLCommandBufferStatusCompleted, "GPU work failed");
}

void descriptors(id<MTLCommandQueue> queue) {
    const auto shape = rgba_tiles(base, 128, 128);
    auto image = make_texture(queue.device, shape);
    auto incorrect = shape;
    incorrect.size -= 4;
    reject([&] { MetalResidentTexture bad(queue, image, incorrect, 0, 1); });
    reject([&] { MetalResidentTexture bad(nil, image, shape, 0, 1); });
    reject([&] { MetalResidentTexture bad(queue, image, shape, 0, 0); });
    reject([&] { MetalResidentTexture bad(queue, make_texture(queue.device, shape, true), shape, 0, 1); });
    reject([&] { MetalResidentTexture bad(queue, make_texture(queue.device, shape, false, 2), shape, 0, 1); });
    for (auto unsupported : {rgba_tiles(base, 128, 127), rgba_tiles(base, 64, 128), rgba_tiles(base, 2048, 1152)})
        check(!MetalResidentTexture::eligible(make_texture(queue.device, unsupported), unsupported),
              "partial or oversized target admitted");
    MetalResidentTexture producer(queue, image, shape, 0, 1);
    auto work = [queue commandBuffer];
    auto blit = [work blitCommandEncoder];
    reject([&] { producer.load(blit, image); });
    reject([&] { producer.load(blit, make_texture(queue.device, rgba_tiles(base, 256, 128))); });
    const auto wrong = color_tiles(base, 128, 128, TiledPixelFormat::rg16_float);
    reject([&] { producer.load(blit, make_texture(queue.device, wrong)); });
    finish(work, blit);
}

void chain(id<MTLCommandQueue> queue, TiledSurface shape) {
    auto source = make_texture(queue.device, shape);
    auto destination = make_texture(queue.device, shape);
    std::vector<uint8_t> linear(shape.size), expected(shape.size), guest(shape.size + 32, 0xa5);
    for (size_t i = 0; i < linear.size(); ++i)
        linear[i] = uint8_t(i ^ (i >> 5) ^ (i >> 12) ^ (i >> 16));
    write_guest_surface(shape, linear, expected);
    auto packed = [queue.device newBufferWithBytes:linear.data() length:linear.size()
                                          options:MTLResourceStorageModeShared];
    check(packed != nil, "producer input missing");
    auto work = [queue commandBuffer];
    auto blit = [work blitCommandEncoder];
    [blit copyFromBuffer:packed sourceOffset:0 sourceBytesPerRow:shape.row_bytes() sourceBytesPerImage:shape.size
              sourceSize:MTLSizeMake(shape.width, shape.height, 1) toTexture:source destinationSlice:0
        destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    finish(work, blit);

    MetalResidentTexture producer(queue, source, shape, 0, 1);
    source = nil;
    work = [queue commandBuffer];
    blit = [work blitCommandEncoder];
    producer.load(blit, destination);
    finish(work, blit);
    MetalResidentTexture consumer(queue, destination, shape, 0, 2);
    destination = nil;
    const auto guard = [](uint8_t b) { return b == 0xa5; };
    auto output = std::span(guest).subspan(16, shape.size);
    reject([&] { consumer.materialize(output.first(shape.size - 1)); });
    reject([&] { consumer.materialize(guest); });
    check(std::ranges::all_of(guest, guard), "early guest writes");
    for (const ResidentTexture* image : {&consumer, &producer}) {
        image->materialize(output);
        check(std::ranges::equal(output, expected), "deferred tiling mismatch");
        check(std::all_of(guest.begin(), guest.begin() + 16, guard) &&
              std::all_of(guest.end() - 16, guest.end(), guard), "overwritten guard");
        std::ranges::fill(output, 0);
    }
}
}

int main() try {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        auto queue = [device newCommandQueue];
        check(queue != nil, "queue unavailable");
        descriptors(queue);
        for (auto format : {TiledPixelFormat::rgba8_unorm, TiledPixelFormat::rg16_float,
                            TiledPixelFormat::rgba16_float})
            chain(queue, color_tiles(base, 256, 256, format));
    }
    return 0;
} catch (const Error& error) {
    std::cerr << error.reason << '\n';
    return 1;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
