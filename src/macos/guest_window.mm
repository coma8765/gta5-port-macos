#import "guest_window.hpp"
#import "guest_input.h"
#import "metal_stream.h"
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#include <atomic>

@interface PS5GuestWindowDelegate : NSObject <NSWindowDelegate>
@property(nonatomic, readonly) BOOL closed;
@property(nonatomic) CAMetalLayer *surface;
@property(nonatomic) CADisplayLink *link API_AVAILABLE(macos(14.0));
@property(nonatomic, copy) void (^tick)(void);
@property(nonatomic, copy) void (^onClose)(void);
- (void)layout:(NSWindow *)window;
- (void)stopPacing;
- (ps5::macos::Cadence&)cadence;
- (BOOL)updateVisibility:(NSWindow *)window;
@end

@implementation PS5GuestWindowDelegate {
    ps5::macos::Cadence _cadence;
}
- (ps5::macos::Cadence&)cadence { return _cadence; }
- (BOOL)updateVisibility:(NSWindow *)window {
    BOOL visible = !window.miniaturized && (window.occlusionState & NSWindowOcclusionStateVisible);
    _cadence.visibility(visible, CACurrentMediaTime());
    return visible;
}
// NSView's display link can stop before the first hidden tick.
- (void)windowDidChangeOcclusionState:(NSNotification *)notification {
    [self updateVisibility:notification.object];
}
- (void)windowDidMiniaturize:(NSNotification *)notification {
    _cadence.visibility(false, CACurrentMediaTime());
}
- (void)windowDidDeminiaturize:(NSNotification *)notification {
    [self updateVisibility:notification.object];
}
- (void)windowWillClose:(NSNotification *)notification {
    _closed = YES;
    auto callback = self.onClose;
    [self stopPacing];
    if (callback) callback();
}
- (void)stopPacing {
    if (@available(macOS 14.0, *)) {
        [_link invalidate];
        _link = nil;
    }
    _tick = nil;
    _onClose = nil;
}
- (void)refresh:(CADisplayLink *)sender API_AVAILABLE(macos(14.0)) {
    auto callback = self.tick;
    if (callback) callback();
}
- (void)layout:(NSWindow *)window {
    if (!_surface) return;
    const auto size = window.contentView.bounds.size;
    const auto pixels = _surface.drawableSize;
    const auto scale = window.backingScaleFactor;
    const auto box = ps5::macos::fit(size.width, size.height, scale, pixels.width, pixels.height);
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _surface.contentsScale = scale;
    _surface.frame = CGRectMake(box.x, box.y, box.width, box.height);
    [CATransaction commit];
}
- (void)windowDidResize:(NSNotification *)notification {
    [self layout:notification.object];
}
- (void)windowDidChangeBackingProperties:(NSNotification *)notification {
    [self layout:notification.object];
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
    bool streaming{};
    PS5GuestWindowDelegate *delegate{};
    PS5GuestInputView *input{};
    CAMetalLayer *layer{};
    id<MTLCommandQueue> queue{};

    PS5GuestInputView *input_view() {
        if (!input) input = [[PS5GuestInputView alloc] initWithFrame:NSZeroRect];
        return input;
    }

    void open(const LinearFrame& frame, NSString *title = @"Live guest") {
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
                                    (streaming ? NSWindowCollectionBehaviorFullScreenPrimary
                                               : NSWindowCollectionBehaviorFullScreenAuxiliary);
        window.title = title;
        if (!streaming) window.contentAspectRatio = NSMakeSize(frame.width, frame.height);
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
        if (streaming) {
            auto background = [CALayer layer];
            background.backgroundColor = NSColor.blackColor.CGColor;
            layer.autoresizingMask = kCALayerNotSizable;
            layer.drawableSize = CGSizeMake(frame.width, frame.height);
            [background addSublayer:layer];
            view.layer = background;
            delegate.surface = layer;
        } else {
            view.layer = layer;
        }
        view.wantsLayer = YES;
        window.contentView = view;
        [delegate layout:window];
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
        if (state.streaming) throw std::runtime_error("stream_window_busy");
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

// Acquiring a drawable can block. Serialize blits off the AppKit thread.
// Keep only immutable submission data and a cancellation bit on that queue.
// Post both result events back to the originating session on the main queue.
namespace {
void encode(CAMetalLayer *layer, id<MTLCommandQueue> queue, id<MTLTexture> source,
            std::shared_ptr<std::atomic<bool>> stopped, std::weak_ptr<FrameQueue> frames, FrameId id_) {
    if (stopped->load()) return;
    auto drawable = [layer nextDrawable];
    if (stopped->load()) return;

    void (^finish)(const char *) = ^(const char *error) {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (auto session = frames.lock()) session->copied(id_, error);
        });
    };
    if (!drawable) return finish("drawable_unavailable");
    if (drawable.texture.width != source.width || drawable.texture.height != source.height)
        return finish("unexpected_drawable_size");
    auto command = [queue commandBuffer];
    auto copy = [command blitCommandEncoder];
    if (!copy) return finish("presentation_encoder");
    [copy copyFromTexture:source sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                sourceSize:MTLSizeMake(source.width, source.height, 1)
                 toTexture:drawable.texture destinationSlice:0 destinationLevel:0
         destinationOrigin:MTLOriginMake(0, 0, 0)];
    [copy endEncoding];
    [command addCompletedHandler:^(id<MTLCommandBuffer> result) {
        finish(result.status == MTLCommandBufferStatusCompleted ? nullptr : "presentation_command");
    }];
    [drawable addPresentedHandler:^(id<MTLDrawable> result) {
        auto seconds = result.presentedTime;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (auto session = frames.lock()) session->presented(id_, seconds);
        });
    }];
    if (stopped->load()) return;
    [command presentDrawable:drawable];
    [command commit];
}
}

struct MetalStream::State {
    struct Slot {
        FrameId key{};
        id<MTLTexture> texture{};
    };
    std::array<Slot, 2> slots{};
    std::shared_ptr<FrameQueue> frames = std::make_shared<FrameQueue>();
    std::shared_ptr<std::atomic<bool>> stopped = std::make_shared<std::atomic<bool>>(false);
    dispatch_queue_t worker = dispatch_queue_create("org.ps5probes.presentation", DISPATCH_QUEUE_SERIAL);
};

MetalStream::MetalStream(uint32_t width, uint32_t height, Source source)
    : state_(std::make_unique<State>()) {
    frame_extent(width, height, width * 4, PixelFormat::bgra8);
    auto& host = *window_.impl_;
    host.streaming = true;
    host.open({width, height, width * 4, PixelFormat::bgra8, {}},
              source == Source::generated ? @"Generated Metal demo" : @"Live guest");
    [host.delegate layout:host.window];
}

MetalStream::~MetalStream() { stop(); }

id<MTLDevice> MetalStream::device() const {
    require_main();
    return window_.impl_->layer.device;
}

uint64_t MetalStream::session() const {
    require_main();
    return state_->frames ? state_->frames->session() : 0;
}

bool MetalStream::submit(FrameId key, id<MTLTexture> texture) {
    require_main();
    auto& host = *window_.impl_;
    if (!state_->frames || host.delegate.closed) return false;
    const auto extent = host.layer.drawableSize;
    if (!texture || texture.device != device() || texture.textureType != MTLTextureType2D ||
        texture.width != extent.width || texture.height != extent.height ||
        texture.pixelFormat != MTLPixelFormatBGRA8Unorm || texture.framebufferOnly ||
        texture.storageMode == MTLStorageModeMemoryless)
        throw std::runtime_error("unsupported_presentation_texture");
    for (auto& slot : state_->slots) {
        if (slot.texture) continue;
        if (!state_->frames->submit(key)) return false;
        slot.key = key;
        slot.texture = texture;
        return true;
    }
    return false;
}

void MetalStream::complete(FrameId key) {
    require_main();
    if (state_->frames) state_->frames->complete(key);
}

void MetalStream::flip(FrameId key) {
    require_main();
    if (state_->frames) state_->frames->flip(key);
}

bool MetalStream::pump() {
    require_main();
    if (!state_->frames) return false;
    auto& host = *window_.impl_;
    if (host.delegate.closed) {
        stop();
        return false;
    }
    if (![host.delegate updateVisibility:host.window]) return true;
    if (auto ready = state_->frames->ready()) {
        for (auto& slot : state_->slots) {
            if (slot.key != *ready) continue;
            auto texture = slot.texture;
            auto layer = host.layer;
            auto queue = host.queue;
            auto stopped = state_->stopped;
            std::weak_ptr<FrameQueue> frames = state_->frames;
            dispatch_async(state_->worker, ^{
                @autoreleasepool {
                    encode(layer, queue, texture, stopped, frames, *ready);
                }
            });
            break;
        }
    }
    return true;
}

std::optional<Receipt> MetalStream::retire() {
    require_main();
    if (!state_->frames || window_.impl_->delegate.closed) return {};
    auto receipt = state_->frames->retire();
    if (receipt) {
        [window_.impl_->delegate cadence].record(*receipt);
        for (auto& slot : state_->slots)
            if (slot.key == receipt->id) slot = {};
    }
    return receipt;
}

void MetalStream::pace(float hz, void (^tick)(void), void (^closed)(void)) {
    require_main();
    if (!std::isfinite(hz) || hz < 1 || hz > 240 || !tick || !closed || !state_->frames)
        throw std::invalid_argument("invalid_display_cadence");
    auto& host = *window_.impl_;
    auto delegate = host.delegate;
    if (delegate.closed) return closed();
    [delegate stopPacing];
    if (@available(macOS 14.0, *)) {
        auto link = [host.input displayLinkWithTarget:delegate selector:@selector(refresh:)];
        if (!link) throw std::runtime_error("display_link_unavailable");
        delegate.link = link;
        delegate.tick = tick;
        delegate.onClose = closed;
        link.preferredFrameRateRange = CAFrameRateRangeMake(1, hz, hz);
        [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    } else {
        throw std::runtime_error("display_link_unavailable");
    }
}

FrameStats MetalStream::stats() const {
    require_main();
    return [window_.impl_->delegate cadence].stats();
}

void MetalStream::interruptCadence() {
    require_main();
    [window_.impl_->delegate cadence].interrupt(CACurrentMediaTime());
}

void MetalStream::stop() {
    require_main();
    if (!state_->frames) return;
    state_->stopped->store(true);
    state_->frames.reset();
    state_->slots = {};
    window_.keyboard()->reset();
    auto& host = *window_.impl_;
    [host.delegate stopPacing];
    if (!host.delegate.closed) [host.window close];
}
}
