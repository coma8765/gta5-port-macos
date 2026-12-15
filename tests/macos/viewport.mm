#import "macos/viewport.h"
#import <QuartzCore/QuartzCore.h>
#include "macos/viewport_attempt.hpp"

#include <cstdio>
#include <limits>
#include <vector>
#include <stdexcept>
#include <string_view>

using namespace presentation;
using namespace std::chrono_literals;

void check(bool ok, const char *why) {
    if (!ok) throw std::runtime_error(why);
}

static void verify() {
    const auto now = Clock::time_point{}, end = now + 5s;
    auto status = [&](const ViewportAttempt& a) { return a.status(now, end, false); };
    for (bool gpuFirst : {true, false}) {
        ViewportAttempt a;
        if (gpuFirst) a.copied = true;
        else a.time = 1.25;
        check(status(a) == Action::wait, "one callback cannot release the texture");
        a.time = 1.25;
        a.copied = true;
        check(status(a) == Action::credit, "matching callbacks did not earn credit");
        check(a.status(end, end, false) == Action::timeout, "expired presentation");
        check(a.status(now, end, true) == Action::closed, "closed window");
        a.cancelled.store(true);
        check(status(a) == Action::closed, "late presentation after reset");
    }
    for (double time : {0., -1., std::numeric_limits<double>::infinity(),
                        std::numeric_limits<double>::quiet_NaN()}) {
        ViewportAttempt a;
        a.time = time;
        check(status(a) == Action::wait, "retried before command completion");
        a.copied = true;
        check(status(a) == Action::refresh, "invalid time earned credit");
    }
}

// Visible generated probe only. Never read drawable contents back.
static int desktop() {
    auto device = MTLCreateSystemDefaultDevice();
    [NSApplication sharedApplication];
    if (!device || !NSScreen.mainScreen) return 77;
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    [NSApp finishLaunching];
    auto rect = NSMakeRect(0, 0, 480, 270);
    auto host = [[NSWindow alloc] initWithContentRect:rect styleMask:NSWindowStyleMaskTitled
                                              backing:NSBackingStoreBuffered defer:NO];
    host.releasedWhenClosed = NO;
    host.title = @"Generated viewport test";
    host.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                              NSWindowCollectionBehaviorFullScreenAuxiliary;
    host.level = NSFloatingWindowLevel;
    auto view = [[PS5Viewport alloc] initWithFrame:rect device:device];
    host.contentView = view;
    [host center];
    [host orderFrontRegardless];
    [CATransaction flush];

    auto texture = [&](MTLPixelFormat format) {
        auto descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
            width:320 height:180 mipmapped:NO];
        descriptor.storageMode = MTLStorageModeShared;
        descriptor.usage = MTLTextureUsageShaderRead;
        auto result = [device newTextureWithDescriptor:descriptor];
        check(result != nil, "texture allocation");
        std::vector<uint32_t> data(320 * 180, 0xff885533);
        [result replaceRegion:MTLRegionMake2D(0, 0, 320, 180) mipmapLevel:0
                    withBytes:data.data() bytesPerRow:320 * 4];
        return result;
    };
    auto rgba = texture(MTLPixelFormatRGBA8Unorm);
    auto bgra = texture(MTLPixelFormatBGRA8Unorm);
    __block bool stale = false, busy = false, invalid = false;
    [view presentTexture:nil completion:^(NSString *error) {
        invalid = [error isEqual:@"unsupported_presentation_texture"];
    }];
    [view presentTexture:rgba completion:^(NSString *) { stale = true; }];
    [view presentTexture:bgra completion:^(NSString *error) {
        busy = [error isEqual:@"presentation_busy"];
    }];
    [view reset];
    check(invalid && busy && !stale && view.hidden && !view.lastPresentedTime, "invalid reset");

    double previous = 0;
    for (unsigned i = 0; i < 3; ++i) {
        __block unsigned calls = 0;
        __block NSString *failure = nil;
        auto complete = ^(NSString *error) {
            ++calls;
            failure = NSThread.isMainThread ? error : @"off-main completion";
        };
        if (i == 1) {
            DisplayFrame frame{};
            frame.rgba.fill(255);
            [view presentFrame:frame completion:complete];
        } else {
            [view presentTexture:i == 0 ? bgra : texture(MTLPixelFormatRGBA8Unorm) completion:complete];
        }
        auto deadline = Clock::now() + 6s;
        while (!calls && Clock::now() < deadline) @autoreleasepool {
            // NSRunLoop alone does not dispatch window occlusion changes.
            auto event = [NSApp nextEventMatchingMask:NSEventMaskAny
                    untilDate:[NSDate dateWithTimeIntervalSinceNow:0.005]
                       inMode:NSDefaultRunLoopMode dequeue:YES];
            if (event) [NSApp sendEvent:event];
            [NSApp updateWindows];
        }
        check(!failure, failure.UTF8String);
        check(calls == 1 && !view.hidden && !stale, "missing or stale completion");
        auto size = i == 1 ? CGSizeMake(32, 32) : CGSizeMake(320, 180);
        check(CGSizeEqualToSize(view.drawableSize, size), "wrong presentation extent");
        if (i != 1) {
            check(view.lastPresentedTime > previous, "missing native drawable timestamp");
            previous = view.lastPresentedTime;
        }
    }
    [view reset];
    check(!view.lastPresentedTime, "reset retained display credit");
    [host close];
    return 0;
}

int main(int argc, char **argv) try {
    verify();
    if (argc == 2 && std::string_view(argv[1]) == "--window") {
        @autoreleasepool { return desktop(); }
    }
    return argc == 1 ? 0 : 2;
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
