#import "viewport.h"
#import "texture_copy.hpp"
#include "viewport_attempt.hpp"
#import <QuartzCore/QuartzCore.h>

#include <atomic>
#include <memory>

using presentation::Clock;
using namespace std::chrono_literals;

@implementation PS5Viewport {
    id<MTLCommandQueue> _queue;
    dispatch_queue_t _worker;
    dispatch_group_t _work;
    dispatch_source_t _timeout;
    id<MTLTexture> _texture;
    std::shared_ptr<ps5::macos::TextureCopy> _copy;
    std::shared_ptr<presentation::ViewportAttempt> _attempt;
    id<MTLCommandBuffer> _command;
    id<MTLBuffer> _pixels;
    id<MTLBuffer> _lastGood;
    Clock::time_point _deadline;
    std::shared_ptr<std::atomic<bool>> _presented;
    void (^_completion)(NSString *);
}

- (instancetype)initWithFrame:(NSRect)rect device:(id<MTLDevice>)device {
    if ((self = [super initWithFrame:rect device:device])) {
        self.paused = YES;
        self.framebufferOnly = NO;
        self.autoResizeDrawable = NO;
        self.drawableSize = CGSizeMake(32, 32);
        self.layer.magnificationFilter = kCAFilterNearest;
        self.hidden = YES;
        _queue = [device newCommandQueue];
        _worker = dispatch_queue_create("org.ps5probes.viewport", DISPATCH_QUEUE_SERIAL);
        _copy = std::make_shared<ps5::macos::TextureCopy>();
        self.layer.contentsGravity = kCAGravityResizeAspect;
    }
    return self;
}

- (void)dealloc {
    if (_attempt) _attempt->cancelled.store(true);
    if (_timeout) dispatch_source_cancel(_timeout);
}

- (void)viewDidMoveToWindow {
    [super viewDidMoveToWindow];
    auto center = NSNotificationCenter.defaultCenter;
    [center removeObserver:self name:NSWindowDidChangeOcclusionStateNotification object:nil];
    if (self.window)
        [center addObserver:self selector:@selector(restore:)
                       name:NSWindowDidChangeOcclusionStateNotification object:self.window];
}

- (void)viewDidEndLiveResize {
    [super viewDidEndLiveResize];
    [self restore:nil];
}

- (void)restore:(NSNotification *)notification {
    // A refresh of an already credited frame earns no new presentation.
    if (_lastGood && !_completion && (self.window.occlusionState & NSWindowOcclusionStateVisible))
        [self blit:_lastGood];
}

- (void)cancelTexture {
    if (_attempt) _attempt->cancelled.store(true);
    _attempt.reset();
    _texture = nil;
    _work = nil;
    if (_timeout) dispatch_source_cancel(_timeout);
    _timeout = nil;
}

- (void)reset {
    [self cancelTexture];
    _lastPresentedTime = 0;
    self.hidden = YES;
    _lastGood = nil;
    _pixels = nil;
    _command = nil;
    _completion = nil;
    _presented.reset();
}

- (void)presentFrame:(const DisplayFrame&)frame completion:(void (^)(NSString *))completion {
    if (_completion) return completion(@"presentation_busy");
    if (!_queue) return completion(@"no_command_queue");
    // The drawable is BGRA. Keep the verified RGBA readback unchanged.
    auto bgra = frame.rgba;
    for (size_t i = 0; i < bgra.size(); i += 4) std::swap(bgra[i], bgra[i+2]);
    self.drawableSize = CGSizeMake(32, 32);
    _pixels = [self.device newBufferWithBytes:bgra.data() length:bgra.size()
                                      options:MTLResourceStorageModeShared];
    if (!_pixels) return completion(@"presentation_resources");
    _completion = [completion copy];
    _presented = std::make_shared<std::atomic<bool>>(false);
    _deadline = Clock::now() + 5s;
    self.hidden = NO;
    [self poll];
}

- (void)finish:(NSString *)error {
    const bool native = _texture != nil;
    if (native && error) {
        fprintf(stderr, "%s visible=%d occluded=%d minimized=%d activeSpace=%d copied=%d time=%g\n",
                error.UTF8String, self.window.visible,
                !(self.window.occlusionState & NSWindowOcclusionStateVisible),
                self.window.miniaturized, self.window.onActiveSpace,
                _attempt && _attempt->copied, _attempt ? _attempt->time.value_or(-1) : -1);
    }
    if (native) [self cancelTexture];
    auto completion = _completion;
    _completion = nil;
    _presented.reset();
    _command = nil;
    if (!error) _lastGood = _pixels;
    _pixels = nil;
    if (!_lastGood) self.hidden = !native || error != nil;
    else if (error) [self restore:nil];
    completion(error);
}

- (void)presentTexture:(id<MTLTexture>)texture completion:(void (^)(NSString *))completion {
    [self presentTexture:texture work:nil completion:completion];
}

- (void)presentTexture:(id<MTLTexture>)texture work:(dispatch_group_t)work
            completion:(void (^)(NSString *))completion {
    if (_completion) return completion(@"presentation_busy");
    if (!_queue) return completion(@"no_command_queue");
    if (self.device != _queue.device ||
        !ps5::macos::presentation_source(_queue.device, texture, texture.width, texture.height))
        return completion(@"unsupported_presentation_texture");
    _lastGood = nil;
    _texture = texture;
    _work = work;
    _completion = [completion copy];
    _deadline = Clock::now() + 5s;
    const CGSize extent = CGSizeMake(texture.width, texture.height);
    if (!CGSizeEqualToSize(self.drawableSize, extent)) self.drawableSize = extent;
    self.hidden = NO;

    // A driver or compositor might never deliver one of the callbacks.
    // One deadline covers all retries, including time spent occluded.
    __weak PS5Viewport *weakView = self;
    _timeout = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_timer(_timeout, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC),
                              DISPATCH_TIME_FOREVER, 0);
    __weak dispatch_source_t timer = _timeout;
    dispatch_source_set_event_handler(_timeout, ^{
        PS5Viewport *view = weakView;
        if (view && view->_timeout && view->_timeout == timer) [view finish:@"presentation_timeout"];
    });
    dispatch_activate(_timeout);
    [self drawTexture];
}

- (void)retryTexture {
    auto attempt = _attempt;
    __weak PS5Viewport *weakView = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 16 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        PS5Viewport *view = weakView;
        if (view && view->_attempt == attempt) [view drawTexture];
    });
}

- (void)drawTexture {
    if (!self.window.visible && !self.window.miniaturized) return [self finish:@"window_closed"];
    if (Clock::now() >= _deadline) return [self finish:@"presentation_timeout"];
    auto attempt = _attempt = std::make_shared<presentation::ViewportAttempt>();
    if (!(self.window.occlusionState & NSWindowOcclusionStateVisible)) return [self retryTexture];

    // Serialize nextDrawable and conversion off AppKit. No callback can
    // credit another attempt or release a texture after reset.
    __weak PS5Viewport *weakView = self;
    auto notify = ^(bool copied, double time, NSString *error) {
        dispatch_async(dispatch_get_main_queue(), ^{
            PS5Viewport *view = weakView;
            if (!view || view->_attempt != attempt) return;
            if (error) return [view finish:error];
            if (copied) attempt->copied = true;
            else attempt->time = time;
            const bool ended = !view.window.visible && !view.window.miniaturized;
            using enum presentation::Action;
            switch (attempt->status(Clock::now(), view->_deadline, ended)) {
                case closed: return [view finish:@"window_closed"];
                case timeout: return [view finish:@"presentation_timeout"];
                case wait: return;
                case refresh: return [view retryTexture];
                case credit:
                    view->_lastPresentedTime = *attempt->time;
                    return [view finish:nil];
            }
        });
    };
    auto layer = (CAMetalLayer *)self.layer;
    // AppKit layout can resize the layer independently of MTKView's
    // cached extent, particularly when first showing a hidden viewport.
    const auto size = CGSizeMake(_texture.width, _texture.height);
    if (!CGSizeEqualToSize(layer.drawableSize, size)) layer.drawableSize = size;
    auto queue = _queue;
    auto source = _texture;
    auto converter = _copy;
    auto work = _work;
    auto copy = ^{
        @autoreleasepool {
            if (attempt->cancelled.load()) return;
            auto drawable = [layer nextDrawable];
            if (attempt->cancelled.load()) return;
            if (!drawable) {
                dispatch_async(dispatch_get_main_queue(), ^{
                    PS5Viewport *view = weakView;
                    if (view && view->_attempt == attempt) [view retryTexture];
                });
                return;
            }
            if (drawable.texture.width != source.width || drawable.texture.height != source.height)
                return notify(false, 0, @"unexpected_drawable_size");
            auto command = [queue commandBuffer];
            if (!converter->encode(command, source, drawable.texture))
                return notify(false, 0, @"presentation_encoder");
            [command addCompletedHandler:^(id<MTLCommandBuffer> result) {
                notify(true, 0, result.status == MTLCommandBufferStatusCompleted ? nil : @"presentation_command");
                if (work) dispatch_group_leave(work);
            }];
            [drawable addPresentedHandler:^(id<MTLDrawable> result) {
                notify(false, result.presentedTime, nil);
            }];
            if (attempt->cancelled.load()) return;
            if (work) dispatch_group_enter(work);
            [command presentDrawable:drawable];
            [command commit];
        }
    };
    if (work) dispatch_group_async(work, _worker, copy);
    else dispatch_async(_worker, copy);
}

- (void)poll {
    using presentation::Action;
    if (_command.status == MTLCommandBufferStatusError) return [self finish:@"presentation_command"];
    bool pending = _command && _command.status != MTLCommandBufferStatusCompleted;
    bool closed = !self.window.visible && !self.window.miniaturized;
    switch (presentation::poll(Clock::now(), _deadline, closed, pending, _presented->load())) {
        case Action::closed: return [self finish:@"window_closed"];
        case Action::timeout:
            fprintf(stderr, "presentation_timeout visible=%d occluded=%d minimized=%d command=%ld presented=%d\n",
                    self.window.visible, !(self.window.occlusionState & NSWindowOcclusionStateVisible),
                    self.window.miniaturized, _command ? (long)_command.status : -1L, _presented->load());
            return [self finish:@"presentation_timeout"];
        case Action::credit: return [self finish:nil];
        case Action::wait: break;
        case Action::refresh:
            if (self.window.occlusionState & NSWindowOcclusionStateVisible) {
                if (auto error = [self blit:_pixels]) return [self finish:error];
            }
            break;
    }
    // Each attempt has a distinct flag. Timers and drawable callbacks may
    // outlive reset, a closed window or a subsequent session.
    auto attempt = _presented;
    __weak PS5Viewport *weakView = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 16 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        PS5Viewport *view = weakView;
        if (view && attempt == view->_presented) [view poll];
    });
}

- (NSString *)blit:(id<MTLBuffer>)pixels {
    auto layer = (CAMetalLayer *)self.layer;
    layer.drawableSize = CGSizeMake(32, 32);
    auto drawable = [layer nextDrawable];
    if (!drawable) return nil;
    if (drawable.texture.width != 32 || drawable.texture.height != 32)
        return @"unexpected_drawable_size";
    auto command = [_queue commandBuffer];
    auto copy = [command blitCommandEncoder];
    if (!copy) return @"presentation_encoder";
    [copy copyFromBuffer:pixels sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:pixels.length
              sourceSize:MTLSizeMake(32, 32, 1) toTexture:drawable.texture destinationSlice:0
        destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [copy endEncoding];
    if (auto presented = _presented) {
        _command = command;
        [drawable addPresentedHandler:^(id<MTLDrawable> result) {
            if (result.presentedTime > 0) presented->store(true);
        }];
    }
    [command presentDrawable:drawable];
    [command commit];
    return nil;
}
@end
