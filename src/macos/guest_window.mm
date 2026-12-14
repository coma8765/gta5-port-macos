#import "guest_window.hpp"
#import "guest_input.h"
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#include <atomic>

@interface PS5GuestWindowDelegate : NSObject <NSWindowDelegate>
@property(nonatomic, readonly) BOOL closed;
@end

@implementation PS5GuestWindowDelegate
- (void)windowWillClose:(NSNotification *)notification {
    _closed = YES;
}
@end

namespace ps5::macos {
namespace {
using Clock = std::chrono::steady_clock;

void require_main() {
    if (!NSThread.isMainThread) throw std::runtime_error("guest_window_main_thread_required");
}

// Bound the batch so sustained input cannot starve the guest or its deadline.
void events(bool wait) {
    @autoreleasepool {
        for (unsigned i = 0; i < 32; ++i) {
            auto until = wait && !i ? [NSDate dateWithTimeIntervalSinceNow:0.001] : NSDate.distantPast;
            auto event = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:until
                                               inMode:NSDefaultRunLoopMode dequeue:YES];
            if (!event) break;
            [NSApp sendEvent:event];
        }
        [NSApp updateWindows];
    }
}
}

struct GuestWindow::Impl {
    NSWindow *window{};
    PS5GuestWindowDelegate *delegate{};
    PS5GuestInputView *input{};
    CAMetalLayer *layer{};
    id<MTLCommandQueue> queue{};

    PS5GuestInputView *input_view() {
        if (!input) input = [[PS5GuestInputView alloc] initWithFrame:NSZeroRect];
        return input;
    }

    void open(const LinearFrame& frame) {
        if (!NSApp) {
            [NSApplication sharedApplication];
            [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
            [NSApp finishLaunching];
        }
        auto screen = NSScreen.mainScreen;
        if (!screen) throw std::runtime_error("no_display");
        auto device = MTLCreateSystemDefaultDevice();
        queue = [device newCommandQueue];
        if (!queue) throw std::runtime_error("no_command_queue");
        auto size = screen.visibleFrame.size;
        const auto scale = std::min(size.width * 0.75 / frame.width, size.height * 0.75 / frame.height);
        auto rect = NSMakeRect(0, 0, frame.width * scale, frame.height * scale);
        window = [[NSWindow alloc] initWithContentRect:rect
            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                      NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable
            backing:NSBackingStoreBuffered defer:NO];
        if (!window) throw std::runtime_error("guest_window_unavailable");
        delegate = [PS5GuestWindowDelegate new];
        window.delegate = delegate;
        window.releasedWhenClosed = NO;
        window.collectionBehavior = NSWindowCollectionBehaviorMoveToActiveSpace |
                                    NSWindowCollectionBehaviorFullScreenAuxiliary;
        window.title = @"Live guest";
        window.contentAspectRatio = NSMakeSize(frame.width, frame.height);
        auto view = input_view();
        view.frame = rect;
        layer = [CAMetalLayer layer];
        layer.frame = view.bounds;
        layer.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
        layer.device = device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = NO;
        layer.magnificationFilter = kCAFilterNearest;
        layer.contentsGravity = kCAGravityResizeAspect;
        view.layer = layer;
        view.wantsLayer = YES;
        window.contentView = view;
        [window center];
        [window makeFirstResponder:view];
        [window makeKeyAndOrderFront:nil];
        [window orderFrontRegardless];
        [window displayIfNeeded];
        [NSApp activate];
        [CATransaction flush];
    }
};

GuestWindow::GuestWindow() : impl_(std::make_unique<Impl>()) {
    require_main();
}

GuestWindow::~GuestWindow() {
    if (impl_->window && !impl_->delegate.closed) [impl_->window close];
}

std::shared_ptr<GuestKeyboard> GuestWindow::keyboard() const {
    require_main();
    return [impl_->input_view() keyboard];
}

bool GuestWindow::poll() {
    require_main();
    if (impl_->window && !impl_->delegate.closed) events(false);
    return !impl_->delegate.closed;
}

double GuestWindow::present(const LinearFrame& frame, Clock::time_point deadline, std::stop_token cancel) {
    require_main();
    @autoreleasepool {
        auto& state = *impl_;
        auto check = [&](const char* timeout = "presentation_timeout") {
            if (state.delegate.closed) throw std::runtime_error("window_closed");
            if (cancel.stop_requested()) {
                // A worker can retain this keyboard until session teardown,
                // even when cancellation leaves the focused window open.
                if (state.input) [state.input keyboard]->reset();
                throw std::runtime_error("cancelled");
            }
            if (Clock::now() >= deadline) throw std::runtime_error(timeout);
        };
        check();
        const auto length = packed_size(frame);
        if (!state.window) state.open(frame);
        events(false);
        check();
        auto layer = state.layer;
        layer.drawableSize = CGSizeMake(frame.width, frame.height);
        auto pixels = [layer.device newBufferWithLength:length options:MTLResourceStorageModeShared];
        if (!pixels) throw std::runtime_error("presentation_resources");
        copy_bgra(frame, {static_cast<uint8_t *>(pixels.contents), length});
        check();
        // The compositor can drop a drawable while ordering a new window.
        // Retry only the same detached pixels, under the original deadline.
        for (;;) @autoreleasepool {
            check();
            while (!(state.window.occlusionState & NSWindowOcclusionStateVisible)) {
                events(true);
                check("presentation_occluded");
            }
            auto drawable = [layer nextDrawable];
            check();
            if (!drawable) {
                events(true);
                continue;
            }
            if (drawable.texture.width != frame.width || drawable.texture.height != frame.height)
                throw std::runtime_error("unexpected_drawable_size");
            auto command = [state.queue commandBuffer];
            auto blit = [command blitCommandEncoder];
            if (!blit) throw std::runtime_error("presentation_encoder");
            [blit copyFromBuffer:pixels sourceOffset:0 sourceBytesPerRow:4 * frame.width sourceBytesPerImage:length
                      sourceSize:MTLSizeMake(frame.width, frame.height, 1) toTexture:drawable.texture
                destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];

            // Per-submission state can outlive the window after timeout or close.
            auto timestamp = std::make_shared<std::atomic<double>>(-1.0);
            [drawable addPresentedHandler:^(id<MTLDrawable> result) {
                timestamp->store(result.presentedTime);
            }];
            check();
            [command presentDrawable:drawable];
            [command commit];
            [CATransaction flush];
            for (;;) {
                events(true);
                check();
                if (command.status == MTLCommandBufferStatusError)
                    throw std::runtime_error("presentation_command");
                const auto time = timestamp->load();
                if (command.status == MTLCommandBufferStatusCompleted && time != -1.0) {
                    if (window_detail::presented(time)) return time;
                    break;
                }
            }
        }
    }
}
}
