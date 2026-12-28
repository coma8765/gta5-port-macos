#import <Foundation/Foundation.h>
#include "realtime_tiled_readback.hpp"

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace ps5::gpu;

namespace {
constexpr Address base = 0x10000000;

id<MTLBuffer> buffer(id<MTLDevice> device, size_t length) {
    auto result = [device newBufferWithLength:length options:MTLResourceStorageModeShared];
    if (!result) throw std::runtime_error("buffer allocation failed");
    return result;
}

void invalid_extents(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    RealtimeTiledReadback tiler{};
    const auto surface = rgba_tiles(base, 128, 64);
    const size_t active = surface.row_bytes() * surface.height;
    auto pixels = buffer(device, active + 256);
    auto padding = buffer(device, surface.size);
    auto output = buffer(device, surface.size);
    auto short_buffer = buffer(device, surface.size - 16);
    auto reject = [&](const char* name, TiledSurface shape, size_t offset,
                      id<MTLBuffer> fill, id<MTLBuffer> dst, size_t out_offset = 0) {
        try {
            (void)tiler.encode(device, [queue commandBuffer], shape, pixels, offset, fill, dst, out_offset);
        } catch (const Error& e) {
            if (std::string_view(e.reason) == "realtime_swizzle_extent" &&
                !tiler.pipeline && !tiler.coordinates) return;
            throw;
        }
        throw std::runtime_error(name);
    };
    reject("partial tile width", rgba_tiles(base, 127, 64), 256, padding, output);
    reject("misaligned uint4", surface, 8, padding, output);
    reject("misaligned input without output", surface, 1, padding, nil);
    reject("offset past end", surface, pixels.length + 16, padding, output);
    reject("short linear span", surface, 272, padding, output);
    reject("short padding", surface, 256, short_buffer, output);
    reject("short output", surface, 256, padding, short_buffer);
    reject("short output tail", surface, 256, padding, output, 16);
    reject("overflowing output offset", surface, 256, padding, output, SIZE_MAX - 15);
    reject("misaligned output", surface, 256, padding, buffer(device, surface.size + 16), 8);
    auto bad = surface;
    bad.size -= 16;
    reject("noncanonical size", bad, 256, short_buffer, short_buffer);
    reject("eight-byte pixels", color_tiles(base, 128, 32, TiledPixelFormat::rgba16_float),
           256, padding, output);
}

void optional_setup(RealtimeTiledReadback& tiler, id<MTLDevice> device, id<MTLCommandQueue> queue) {
    const auto surface = rgba_tiles(base, 128, 64);
    auto pixels = buffer(device, surface.row_bytes() * surface.height);
    auto padding = buffer(device, surface.size);
    auto output = buffer(device, surface.size);
    std::memset(output.contents, 0xa5, surface.size);
    auto commands = [queue commandBuffer];
    if (!commands) throw std::runtime_error("command buffer unavailable");
    // Simulate output allocation and library creation failures independently.
    if (tiler.encode(device, commands, surface, pixels, 0, padding, nil) ||
        tiler.encode(nil, commands, surface, pixels, 0, padding, output) ||
        tiler.pipeline || tiler.coordinates)
        throw std::runtime_error("partial swizzle setup");
    auto blit = [commands blitCommandEncoder];
    if (!blit) throw std::runtime_error("fallback command buffer unavailable");
    [blit fillBuffer:padding range:NSMakeRange(0, surface.size) value:0x55];
    [blit endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    const auto* data = static_cast<const uint8_t*>(output.contents);
    if (commands.status != MTLCommandBufferStatusCompleted ||
        !std::all_of(data, data + surface.size, [](uint8_t b) { return b == 0xa5; }))
        throw std::runtime_error("fallback modified output");

    // A retry can prepare successfully. Failure to open the encoder must
    // still be reported, so the caller cannot publish stale output.
    try {
        (void)tiler.encode(device, nil, surface, pixels, 0, padding, output);
    } catch (const Error& e) {
        if (std::string_view(e.reason) == "realtime_swizzle_encoder_failed") return;
        throw;
    }
    throw std::runtime_error("encoder failure treated as optional");
}

void compare(RealtimeTiledReadback& tiler, id<MTLDevice> device, id<MTLCommandQueue> queue,
             Word width, Word height, size_t offset, size_t out_offset = 0) {
    const auto surface = rgba_tiles(base, width, height);
    const size_t active = size_t(surface.row_bytes()) * height;
    auto pixels = buffer(device, offset + active);
    auto padding = buffer(device, surface.size);
    auto output = buffer(device, out_offset + surface.size + (out_offset ? 64 : 0));
    std::memset(output.contents, 0xa5, output.length);
    auto* linear = static_cast<uint8_t*>(pixels.contents);
    std::memset(linear, 0x55, offset);
    for (size_t i = 0; i < active / 4; ++i) {
        const Word rgba = Word(i) * 0x9e3779b1u + 0x12345678u;
        std::memcpy(linear + offset + i * 4, &rgba, 4);
    }
    // The scalar guest writer uses the per-pixel equation, independent of
    // the GPU's inverse block lookup. Seed inactive bytes with a varying fill.
    std::vector<uint8_t> expected(surface.size);
    for (size_t i = 0; i < expected.size(); ++i)
        expected[i] = uint8_t(i ^ (i >> 8) ^ (i >> 16) ^ (i >> 24));
    std::memcpy(padding.contents, expected.data(), expected.size());
    write_guest_surface(surface, {linear + offset, active}, expected);
    auto* begin = static_cast<uint8_t*>(output.contents);
    auto* actual = begin + out_offset;
    std::transform(expected.begin(), expected.end(), actual, [](uint8_t x) { return uint8_t(~x); });

    auto commands = [queue commandBuffer];
    if (!tiler.encode(device, commands, surface, pixels, offset, padding, output, out_offset))
        throw std::runtime_error("swizzle unexpectedly unavailable");
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted)
        throw std::runtime_error("swizzle command failed");
    const auto guard = [](uint8_t byte) { return byte == 0xa5; };
    if (!std::all_of(begin, actual, guard) || !std::all_of(actual + surface.size, begin + output.length, guard))
        throw std::runtime_error("swizzle clobbered adjacent bytes");
    auto mismatch = std::mismatch(expected.begin(), expected.end(), actual);
    if (mismatch.first != expected.end()) {
        std::cerr << width << 'x' << height << " byte " << mismatch.first - expected.begin()
                  << " expected " << unsigned(*mismatch.first) << " got " << unsigned(*mismatch.second) << '\n';
        throw std::runtime_error("tiled readback mismatch");
    }
}
}

int main() {
    @autoreleasepool {
        try {
            auto device = MTLCreateSystemDefaultDevice();
            if (!device) return 77;
            auto queue = [device newCommandQueue];
            if (!queue) throw std::runtime_error("command queue unavailable");
            invalid_extents(device, queue);
            RealtimeTiledReadback tiler{};
            optional_setup(tiler, device, queue);
            compare(tiler, device, queue, 128, 128, 0);
            compare(tiler, device, queue, 256, 129, 256);
            compare(tiler, device, queue, 256, 129, 256, 16);
            compare(tiler, device, queue, 3840, 2160, 512, 65536);
            return 0;
        } catch (const Error& e) {
            std::cerr << e.reason << '\n';
        } catch (const std::exception& e) {
            std::cerr << e.what() << '\n';
        }
        return 1;
    }
}
