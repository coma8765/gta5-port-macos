#import "RuntimeDisplay.h"
#include "gpu/metal/executor.hpp"
#include "macos/pacing.hpp"
#include "RuntimeTarget.hpp"
#include "runtime/selected_executable.hpp"

using namespace ps5::macos;
using namespace ps5::gpu::metal;

namespace {
FrameId identity(Ticket key) {
    return {key.session, key.sequence, key.generation, unsigned(key.slot)};
}

struct Output {
    Ticket ticket{};
    id<MTLTexture> texture{};
    double cpu{}, gpu{};
};
}

@implementation PS5RuntimeDisplay {
    PS5Viewport *_view;
    std::shared_ptr<RuntimeChannel> _channel;
    std::shared_ptr<Executor> _executor;
    dispatch_queue_t _producer;
    dispatch_group_t _work;
    FrameQueue _frames;
    Cadence _cadence;
    std::array<Output, 2> _outputs;
    RuntimeResources _resources;
    BOOL _generated, _encoding, _showing, _stopped, _drained;
    uint64_t _taken, _peak;
    NSTimer *_timer;
    void (^_resize)(NSSize);
    void (^_update)(NSDictionary *);
    void (^_failure)(NSString *);
    void (^_finished)(void);
}

- (instancetype)initWithViewport:(PS5Viewport *)view channel:(std::shared_ptr<RuntimeChannel>)channel
                       generated:(BOOL)generated resize:(void (^)(NSSize))resize
                          update:(void (^)(NSDictionary *))update failure:(void (^)(NSString *))failure {
    if ((self = [super init])) {
        _view = view;
        _channel = channel;
        _generated = generated;
        if (ps5::runtime::cold_selection_enabled() || ps5::runtime::static_selection_enabled()) _work = dispatch_group_create();
        _resize = [resize copy];
        _update = [update copy];
        _failure = [failure copy];
        _producer = dispatch_queue_create("org.ps5probes.runtime", DISPATCH_QUEUE_SERIAL);
        __weak PS5RuntimeDisplay *weak = self;
        _timer = [NSTimer timerWithTimeInterval:1.0/120 repeats:YES block:^(NSTimer *) {
            [weak pump];
        }];
        [NSRunLoop.mainRunLoop addTimer:_timer forMode:NSRunLoopCommonModes];
    }
    return self;
}

- (RuntimeResources)resources { return _resources; }

- (void)stop { [self closeKeepingDrawable:NO]; }

- (void)closeKeepingDrawable:(BOOL)keep {
    if (_stopped) return;
    _stopped = YES;
    [_timer invalidate];
    _channel->cancel();
    if (!keep) [_view reset];
    // Abandon unacknowledged copies. Never recycle them in another session.
    _outputs = {};
    __block auto owner = std::move(_executor);
    if (_work) {
        // Stop admission immediately, but let accepted command buffers deliver
        // their completions before Executor::stop can suppress them.
        dispatch_group_notify(_work, _producer, ^{
            if (owner) owner->stop();
            owner.reset();
            dispatch_async(dispatch_get_main_queue(), ^{ [self didDrain]; });
        });
        return;
    }
    if (owner) dispatch_async(_producer, ^{ owner->stop(); });
    [self didDrain];
}

- (void)didDrain {
    _drained = YES;
    _channel.reset();
    _resize = nil;
    _update = nil;
    _failure = nil;
    auto done = _finished;
    _finished = nil;
    if (done) done();
}

- (void)fail:(NSString *)reason {
    if (_stopped) return;
    _failure(reason);
    [self stop];
}

- (void)drain:(void (^)(void))finished {
    if (_drained) return finished();
    _paused = NO;
    _finished = [finished copy];
    [self pump];
}

- (void)setPaused:(BOOL)value {
    _paused = value;
    _cadence.interrupt(CACurrentMediaTime());
}

- (void)accept:(Ticket)ticket cpu:(double)cpu {
    if (_stopped) return;
    auto key = identity(ticket);
    if (key.sequence != _taken + 1 || key.slot >= _outputs.size() || !_frames.submit(key))
        return [self fail:@"runtime_ticket"];
    _outputs[key.slot] = {ticket, nil, cpu};
    ++_taken;
    _encoding = NO;
    _frames.flip(key);
}

- (void)complete:(Ticket)ticket texture:(id<MTLTexture>)texture seconds:(double)seconds {
    if (_stopped) return;
    if (!texture || ticket.slot >= _outputs.size() || _outputs[ticket.slot].ticket != ticket)
        return [self fail:@"runtime_gpu"];
    auto& output = _outputs[ticket.slot];
    output.texture = texture;
    _resources.textures[ticket.slot] = texture;
    output.gpu = seconds * 1000;
    _frames.complete(identity(ticket));
    [self pump];
}

- (void)encode {
    _encoding = YES;
    auto channel = _channel;
    auto producer = _producer;
    auto device = _view.device;
    auto session = _frames.session();
    auto executor = _executor;
    auto generated = _generated;
    __weak PS5RuntimeDisplay *weak = self;
    auto work = _work;
    auto encode = ^{
        @autoreleasepool {
            auto fail = ^(NSString *reason) {
                dispatch_async(dispatch_get_main_queue(), ^{ [weak fail:reason]; });
            };
            try {
                if (channel->cancelled()) return;
                const auto start = CACurrentMediaTime();
                RuntimeChannel::Addresses addresses{};
                auto capture = channel->take(addresses);
                if (!capture) return fail(@"runtime_transport");
                verify_display_target(*capture, addresses, generated);
                ObservedBatch batch(*capture);
                auto owner = executor ? executor : std::make_shared<Executor>(device, session);
                if (channel->cancelled()) return;
                auto reservation = owner->submit(capture->sequence, batch,
                    ^(Ticket key, id<MTLTexture> texture, double seconds, NSError *error) {
                        // Queue acceptance first even for an immediate completion.
                        dispatch_async(producer, ^{
                            dispatch_async(dispatch_get_main_queue(), ^{
                                [weak complete:key texture:error ? nil : texture seconds:seconds];
                                if (work) dispatch_group_leave(work);
                            });
                        });
                    });
                if (reservation.status != Admission::accepted) return fail(@"runtime_admission");
                // Completion runs through this same serial producer, so even
                // immediate completion cannot leave before admission enters.
                if (work) dispatch_group_enter(work);
                auto cpu = (CACurrentMediaTime() - start) * 1000;
                dispatch_async(dispatch_get_main_queue(), ^{
                    auto display = weak;
                    if (!display || display->_stopped) return;
                    display->_executor = owner;
                    display->_resources.executor = owner;
                    [display accept:reservation.ticket cpu:cpu];
                });
            } catch (const ps5::gpu::Error& e) {
                fail(@(e.reason));
            } catch (const std::exception& e) {
                fail(@(e.what()));
            }
        }
    };
    if (work) dispatch_group_async(work, producer, encode);
    else dispatch_async(producer, encode);
}

- (void)shown:(FrameId)key error:(NSString *)error {
    if (_stopped) return;
    if (error) return [self fail:error];
    _frames.copied(key);
    _frames.presented(key, _view.lastPresentedTime);
    auto receipt = _frames.retire();
    if (!receipt || receipt->error || receipt->id != key) return [self fail:@"runtime_receipt"];
    _cadence.record(*receipt);
    auto stats = _cadence.stats();
    auto& output = _outputs[key.slot];
    auto ticket = output.ticket;
    NSDictionary *metrics = @{@"session": @(key.session), @"presented": @(stats.presented),
        @"fps": @(stats.fps), @"cpu_ms": @(output.cpu), @"gpu_ms": @(output.gpu),
        @"depth": @(_channel->submitted() - _channel->retired()), @"peak": @(_peak),
        @"p95_ms": @(stats.p95_ms)};
    output = {};
    auto owner = _executor;
    auto channel = _channel;
    __weak PS5RuntimeDisplay *weak = self;
    dispatch_async(_producer, ^{
        bool ok = owner->retire(ticket) && channel->retire(ticket.sequence, true);
        dispatch_async(dispatch_get_main_queue(), ^{
            auto display = weak;
            if (!display || display->_stopped) return;
            if (!ok) return [display fail:@"runtime_retirement"];
            display->_showing = NO;
            display->_update(metrics);
            [display pump];
        });
    });
}

- (void)pump {
    if (_stopped || _paused) return;
    if (_channel->cancelled()) return [self fail:@"runtime_cancelled"];
    auto submitted = _channel->submitted();
    auto retired = _channel->retired();
    // The compositor owns the last confirmed drawable. A one-shot worker
    // can exit without hiding it or retaining its source texture.
    if (_finished && !_showing && submitted == retired)
        return [self closeKeepingDrawable:retired > 0];
    _peak = std::max(_peak, submitted - retired);
    if (!_encoding && _taken < submitted) [self encode];
    if (_showing) return;
    if (auto ready = _frames.ready()) {
        _showing = YES;
        auto texture = _outputs[ready->slot].texture;
        _resize(NSMakeSize(texture.width, texture.height));
        __weak PS5RuntimeDisplay *weak = self;
        [_view presentTexture:texture work:_work completion:^(NSString *error) {
            [weak shown:*ready error:error];
        }];
    }
}
@end
