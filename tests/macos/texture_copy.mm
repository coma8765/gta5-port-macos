#import <AppKit/AppKit.h>
#import "macos/metal_stream.h"
#import "macos/texture_copy.hpp"

#include <cstdio>
#include <string_view>

namespace {
using namespace ps5::macos;
constexpr unsigned width = 3, height = 2;
using Pixels = std::array<uint8_t, width * height * 4>;
constexpr Pixels rgba{
    255, 42, 0, 255,  55, 66, 77, 128,  17, 33, 250, 0,
    77, 88, 99, 1,    0, 255, 128, 2,   4, 3, 2, 254
};

void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

id<MTLTexture> makeTexture(id<MTLDevice> device, MTLPixelFormat format, MTLTextureUsage usage) {
    auto descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
        width:width height:height mipmapped:NO];
    descriptor.storageMode = MTLStorageModeShared;
    descriptor.usage = usage;
    auto texture = [device newTextureWithDescriptor:descriptor];
    require(texture != nil, "texture allocation");
    return texture;
}

void verify(id<MTLDevice> device) {
    auto queue = [device newCommandQueue];
    auto destination = makeTexture(device, MTLPixelFormatBGRA8Unorm, MTLTextureUsageShaderWrite);
    auto rgbaSource = makeTexture(device, MTLPixelFormatRGBA8Unorm,
                                  MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    auto bgraSource = makeTexture(device, MTLPixelFormatBGRA8Unorm, MTLTextureUsageRenderTarget);
    auto unsupported = makeTexture(device, MTLPixelFormatRGBA8Unorm, MTLTextureUsageRenderTarget);
    auto srgb = makeTexture(device, MTLPixelFormatRGBA8Unorm_sRGB, MTLTextureUsageShaderRead);
    require(!presentation_source(device, unsupported, width, height), "RGBA without shader read");
    require(!presentation_source(device, srgb, width, height), "unexpected sRGB conversion");
    require(!presentation_source(device, nil, width, height), "missing texture");
    require(!presentation_source(device, rgbaSource, width + 1, height), "wrong extent");
    require(!presentation_source(nil, rgbaSource, width, height), "wrong device");

    constexpr Pixels bgra{
        0, 42, 255, 255,  77, 66, 55, 128,  250, 33, 17, 0,
        99, 88, 77, 1,    128, 255, 0, 2,   2, 3, 4, 254
    };
    TextureCopy copy;
    auto region = MTLRegionMake2D(0, 0, width, height);
    auto verifyCopy = [&](id<MTLTexture> source, const Pixels& expected) {
        require(presentation_source(device, source, width, height), "source rejected");
        [source replaceRegion:region mipmapLevel:0 withBytes:rgba.data() bytesPerRow:width * 4];
        auto command = [queue commandBuffer];
        require(copy.encode(command, source, destination), "encode failed");
        [command commit];
        [command waitUntilCompleted];
        require(command.status == MTLCommandBufferStatusCompleted, "Metal command failed");
        Pixels actual{};
        [destination getBytes:actual.data() bytesPerRow:width * 4 fromRegion:region mipmapLevel:0];
        require(actual == expected, "unexpected channel or alpha conversion");
    };
    verifyCopy(rgbaSource, bgra);
    // The BGRA fast path must copy the input bytes unchanged. Switching
    // back then catches stale destinations and converter reuse errors.
    verifyCopy(bgraSource, rgba);
    verifyCopy(rgbaSource, bgra);
}

// AppKit can retain a closed window past stream destruction. Its input
// adapter must still be released in both window- and stream-initiated stops.
void retainedWindow(bool closeFirst) {
    NSWindow *host = nil;
    std::weak_ptr<GuestKeyboard> keyboard;
    @autoreleasepool {
        MetalStream stream(width, height, MetalStream::Source::generated);
        host = stream.hostWindow();
        auto keys = stream.window().keyboard();
        keyboard = keys;
        keys->key(0x31, true);
        require(keys->sample(1).buttons != 0, "missing key before close");
        if (closeFirst) [host close];
        stream.stop();
        stream.stop();
        require(stream.window().keyboard() == keys && !keys->sample(2).buttons,
                "stop replaced the keyboard or left keys pressed");
    }

    // Allow deferred focus callbacks to finish without releasing the host.
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (!keyboard.expired() && std::chrono::steady_clock::now() < deadline) {
        @autoreleasepool {
            [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.005]];
        }
    }
    require(keyboard.expired(), "closed window retained keyboard");
    require(host && !host.visible && !host.contentView, "closed window kept input view");
}

// Explicit display probe only. Headless CTest never opens a window.
void present() {
    MetalStream stream(width, height, MetalStream::Source::generated);
    auto source = makeTexture(stream.device(), MTLPixelFormatRGBA8Unorm, MTLTextureUsageShaderRead);
    [source replaceRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0
                withBytes:rgba.data() bytesPerRow:width * 4];
    auto unsupported = makeTexture(stream.device(), MTLPixelFormatRGBA8Unorm, MTLTextureUsageRenderTarget);
    try {
        stream.submit({stream.session(), 1, 1, 0}, unsupported);
        throw std::runtime_error("accepted unreadable RGBA");
    } catch (const std::runtime_error& error) {
        if (std::string_view(error.what()) != "unsupported_presentation_texture") throw;
    }
    using namespace std::chrono;
    auto deadline = steady_clock::now() + seconds(5);
    for (uint64_t sequence = 1; steady_clock::now() < deadline; ++sequence) {
        FrameId key{stream.session(), sequence, 1, 0};
        require(stream.submit(key, source), "failed to submit RGBA");
        stream.complete(key);
        stream.flip(key);
        while (steady_clock::now() < deadline) {
            require(stream.window().poll() && stream.pump(), "early close");
            if (auto receipt = stream.retire()) {
                require(receipt->id == key, "wrong receipt");
                if (receipt->error && std::string_view(receipt->error) == "drawable_dropped") break;
                require(!receipt->error, receipt->error);
                require(receipt->presented > 0, "no presented time");
                return;
            }
            [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.005]];
        }
    }
    throw std::runtime_error("RGBA display timeout");
}
}

int main(int argc, char** argv) try {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device || !MPSSupportsMTLDevice(device)) return 77;
        if (argc == 2 && std::string_view(argv[1]) == "--window") {
            present();
            retainedWindow(false);
            retainedWindow(true);
        }
        else if (argc == 1) verify(device);
        else return 2;
    }
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
