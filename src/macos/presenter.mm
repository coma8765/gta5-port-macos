#import "viewport.h"
#import <QuartzCore/QuartzCore.h>

#include <chrono>
#include <iostream>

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

static int show(NSWindow *window, PS5Viewport *view, const DisplayFrame& frame, unsigned number) {
    auto title = [&](unsigned presented) {
        window.title = [NSString stringWithFormat:
            @"Generated %c   gain %g   frame %u   32×32   fence %u   presented %u",
            frame.variant, frame.gain, number, frame.fence, presented];
    };
    title(number - 1);

    __block bool done = false;
    __block NSString *error = nil;
    [view presentFrame:frame completion:^(NSString *reason) {
        error = reason;
        done = true;
    }];
    while (!done) pump_events();
    if (error) return failure(error.UTF8String);
    title(number);
    std::cout << "presented frame=" << number << " guest=" << frame.variant
              << " fence=" << frame.fence << " gain=" << frame.gain << std::endl;
    auto deadline = Clock::now() + 1s;
    while (window.visible && Clock::now() < deadline) pump_events();
    return 0;
}

int with_window(const std::function<int(const Present&)>& run) {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return failure("no_metal_device", 77);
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
        auto view = [[PS5Viewport alloc] initWithFrame:rect device:device];
        window.contentView = view;
        [window center];
        [window makeKeyAndOrderFront:nil];
        [window orderFrontRegardless];
        [NSApp activate];
        [CATransaction flush];

        unsigned count = 0;
        @try {
            return run([&](const DisplayFrame& frame) {
                int rc = show(window, view, frame, count + 1);
                if (!rc) ++count;
                return rc;
            });
        } @finally {
            [window close];
        }
    }
}
