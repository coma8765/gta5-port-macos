#import <MetalKit/MetalKit.h>
#import <QuartzCore/QuartzCore.h>
#include "presenter.hpp"

#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>

using namespace std::chrono_literals;
using presentation::Clock;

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
    // Allow only one outstanding command. A positive callback can come
    // before completion, or from a previous completed refresh of this frame.
    id<MTLCommandBuffer> command = nil;
    using presentation::Action;
    for (;;) {
        pump_events();
        if (command.status == MTLCommandBufferStatusError) return failure("presentation_command");
        bool pending = command && command.status != MTLCommandBufferStatusCompleted;
        bool closed = !window.visible && !window.miniaturized;
        bool shown = presented->load();
        auto action = presentation::poll(Clock::now(), deadline, closed, pending, shown);
        if (action == Action::closed) return failure("window_closed");
        if (action == Action::timeout) return failure("presentation_timeout");
        if (action == Action::credit) break;
        if (action == Action::wait) continue;
        if (!(window.occlusionState & NSWindowOcclusionStateVisible)) continue;
        @autoreleasepool {
            layer.drawableSize = CGSizeMake(32, 32);
            auto drawable = [layer nextDrawable];
            if (!drawable) continue;
            if (drawable.texture.width != 32 || drawable.texture.height != 32)
                return failure("unexpected_drawable_size");
            command = [queue commandBuffer];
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
        }
    }
    title(number);
    std::cout << "presented frame=" << number << " guest=" << frame.variant
              << " fence=" << frame.fence << " gain=" << frame.gain << std::endl;
    deadline = Clock::now() + 1s;
    while (window.visible && Clock::now() < deadline) pump_events();
    return 0;
}

int with_window(const std::function<int(const Present&)>& run) {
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

        unsigned count = 0;
        @try {
            return run([&](const DisplayFrame& frame) {
                int rc = show(window, layer, queue, frame, count + 1);
                if (!rc) ++count;
                return rc;
            });
        } @finally {
            [window close];
        }
    }
}
