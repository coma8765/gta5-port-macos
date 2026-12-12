#import "viewport.h"
#import <QuartzCore/QuartzCore.h>

#include <atomic>
#include <memory>

using presentation::Clock;
using namespace std::chrono_literals;

@implementation PS5Viewport {
    id<MTLCommandQueue> _queue;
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
    }
    return self;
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

- (void)reset {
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
    auto completion = _completion;
    _completion = nil;
    _presented.reset();
    _command = nil;
    if (!error) _lastGood = _pixels;
    _pixels = nil;
    if (!_lastGood) self.hidden = YES;
    else if (error) [self restore:nil];
    completion(error);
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
