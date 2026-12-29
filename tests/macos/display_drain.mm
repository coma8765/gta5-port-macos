#import "RuntimeDisplay.h"
#include "RuntimeTarget.hpp"
#include "Scene.hpp"

// Real offscreen Metal rendering. Hold the viewport copy until after Stop so
// the teardown race is deterministic without a visible window.
@interface HoldingView : PS5Viewport
@property(nonatomic) dispatch_group_t work;
@property(nonatomic, copy) void (^acknowledge)(NSString *);
@end

@implementation HoldingView
- (void)presentTexture:(id<MTLTexture>)texture work:(dispatch_group_t)work
            completion:(void (^)(NSString *))completion {
    if (!texture || !work || _work) std::exit(1);
    _work = work;
    _acknowledge = completion;
    dispatch_group_enter(work);
}
@end

static void until(BOOL (^done)()) {
    auto end = [NSDate dateWithTimeIntervalSinceNow:5];
    while (!done()) {
        if (end.timeIntervalSinceNow <= 0) std::exit(1);
        [NSRunLoop.mainRunLoop runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
    }
}

int main() {
    using namespace ps5::macos;
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        auto view = [[HoldingView alloc] initWithFrame:NSMakeRect(0, 0, 320, 180) device:device];
        void (^late)(NSString *) = nil;
        for (unsigned i = 0; i != 2; ++i) @autoreleasepool {
            auto channel = std::shared_ptr<RuntimeChannel>(new RuntimeChannel);
            auto capture = Scene::capture({});
            capture.sequence = 1;
            ps5::gpu::FlipRequest flip{};
            auto target = final_draw_target(capture, flip);
            if (!channel->publish(capture, {target.address, 0})) return 1;
            auto display = [[PS5RuntimeDisplay alloc] initWithViewport:view channel:channel generated:YES
                resize:^(NSSize) {} update:^(NSDictionary *) { std::exit(1); }
                failure:^(NSString *reason) { NSLog(@"%@", reason); std::exit(1); }];
            until(^{ return BOOL(view.work != nil); });
            if (late) late(@"obsolete_presentation");
            __block BOOL drained = NO;
            [display stop];
            [display drain:^{ drained = YES; }];
            if (drained || !channel->cancelled()) return 1;
            late = view.acknowledge;
            view.acknowledge = nil;
            dispatch_group_leave(view.work);
            view.work = nil;
            until(^{ return drained; });
            if (channel->presented() || [display resources].executor.lock()) return 1;
        }
    }
    return 0;
}
