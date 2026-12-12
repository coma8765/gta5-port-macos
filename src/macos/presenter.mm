#import <MetalKit/MetalKit.h>
#import <QuartzCore/QuartzCore.h>
#include "presenter.hpp"

#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

static int failure(const char* reason, int status = 1) {
    std::cerr << reason << '\n';
    return status;
}

static void pump_events() {
    @autoreleasepool {
        auto event = [NSApp nextEventMatchingMask:NSEventMaskAny
                                        untilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]
                                           inMode:NSDefaultRunLoopMode dequeue:YES];
        if (event) [NSApp sendEvent:event];
        [NSApp updateWindows];
    }
}

static int show(NSWindow* window, CAMetalLayer* layer, id<MTLCommandQueue> queue,
                const DisplayFrame& frame, unsigned number) {
    // The drawable is BGRA. Keep the verified RGBA readback unchanged.
    auto bgra = frame.rgba;
    for (size_t i = 0; i < bgra.size(); i += 4) std::swap(bgra[i], bgra[i+2]);
    auto pixels = [queue.device newBufferWithBytes:bgra.data() length:bgra.size()
                                            options:MTLResourceStorageModeShared];
    if (!pixels) return failure("presentation_resources");
    auto title = [&](unsigned presented) {
        window.title = [NSString stringWithFormat:
            @"Generated %c   gain %g   frame %u   32×32   fence %u   presented %u",
            frame.variant, frame.gain, number, frame.fence, presented];
    };
    title(number - 1);

    // Refresh until the compositor confirms this frame. A skipped drawable
    // has a zero timestamp. Late callbacks never advance the next frame.
    auto presented = std::make_shared<std::atomic<bool>>(false);
    auto deadline = Clock::now() + 5s;
    while (!presented->load()) {
        if (!window.visible && !window.miniaturized) return failure("window_closed");
        if (Clock::now() >= deadline) return failure("presentation_timeout");
        pump_events();
        if (!(window.occlusionState & NSWindowOcclusionStateVisible)) continue;
        @autoreleasepool {
            layer.drawableSize = CGSizeMake(32, 32);
            auto drawable = [layer nextDrawable];
            if (!drawable) continue;
            if (drawable.texture.width != 32 || drawable.texture.height != 32)
                return failure("unexpected_drawable_size");
            auto command = [queue commandBuffer];
            auto copy = [command blitCommandEncoder];
            if (!copy) return failure("presentation_encoder");
            [copy copyFromBuffer:pixels sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:bgra.size()
                      sourceSize:MTLSizeMake(32, 32, 1) toTexture:drawable.texture destinationSlice:0
                destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [copy endEncoding];
            [drawable addPresentedHandler:^(id<MTLDrawable> result) {
                if (result.presentedTime > 0) presented->store(true);
            }];
            [command presentDrawable:drawable];
            [command commit];
            [command waitUntilCompleted];
            if (command.status != MTLCommandBufferStatusCompleted)
                return failure("presentation_command");
        }
    }
    title(number);
    std::cout << "presented frame=" << number << " guest=" << frame.variant
              << " fence=" << frame.fence << " gain=" << frame.gain << std::endl;
    deadline = Clock::now() + 1s;
    while (window.visible && Clock::now() < deadline) pump_events();
    return 0;
}

int present_frames(std::span<const DisplayFrame> frames) {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return failure("no_metal_device", 77);
        auto queue = [device newCommandQueue];
        if (!queue) return failure("no_command_queue");
        [NSApplication sharedApplication];
        if (!NSScreen.mainScreen) return failure("no_display", 77);
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        [NSApp finishLaunching];
        auto rect = NSMakeRect(0, 0, 576, 576);
        auto window = [[NSWindow alloc] initWithContentRect:rect
            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                      NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable
            backing:NSBackingStoreBuffered defer:NO];
        window.releasedWhenClosed = NO;
        window.level = NSFloatingWindowLevel;
        window.contentAspectRatio = rect.size;
        window.collectionBehavior = NSWindowCollectionBehaviorMoveToActiveSpace |
                                    NSWindowCollectionBehaviorFullScreenAuxiliary;
        auto view = [[MTKView alloc] initWithFrame:rect device:device];
        view.paused = YES;
        view.framebufferOnly = NO;
        view.autoResizeDrawable = NO;
        auto layer = (CAMetalLayer*)view.layer;
        layer.magnificationFilter = kCAFilterNearest;
        window.contentView = view;
        view.drawableSize = CGSizeMake(32, 32);
        [window center];
        [window makeKeyAndOrderFront:nil];
        [window orderFrontRegardless];
        [NSApp activate];
        [CATransaction flush];

        int status = 0;
        unsigned count = 0;
        for (auto& frame : frames) {
            status = show(window, layer, queue, frame, ++count);
            if (status) break;
        }
        [window close];
        return status;
    }
}
