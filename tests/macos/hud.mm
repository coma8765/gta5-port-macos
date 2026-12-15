#import "Hud.h"
#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>

#include <iostream>
#include <stdexcept>

using namespace ps5::macos;

static void check(bool ok, const char *why) {
    if (!ok) throw std::runtime_error(why);
}

static void measurements() {
    Cadence cadence;
    double time = 1;
    cadence.record({{}, time, nullptr});
    for (int i = 1; i <= 100; ++i) {
        time += i * 0.001;
        cadence.record({{}, time, nullptr});
    }
    auto stats = cadence.stats();
    check(std::abs(stats.p99_ms - 99) < 1e-8 && std::abs(stats.p95_ms - 95) < 1e-8,
          "missing or incorrect 99th percentile");

    hud_detail::Samples samples;
    check(!samples.gpu_ms && !samples.latency_ms, "fabricated initial timing");
    samples.completed(0.00125);
    check(samples.completed_count == 1 && samples.gpu_ms == 1.25, "GPU seconds to milliseconds");
    samples.completed(0);
    check(samples.completed_count == 2 && !samples.gpu_ms, "missing timestamps lost completion");
    samples.completed(std::numeric_limits<double>::infinity());
    check(!samples.gpu_ms, "invalid GPU time");
    samples.presented(2'500'000, 2.53125);
    check(samples.latency_ms == 31.25, "input latency");
    samples.presented(0, 3);
    check(!samples.latency_ms, "missing input timestamp");
    samples.presented(4'000'000, 3);
    check(!samples.latency_ms, "presentation predates input");
    check(samples.due(10) && !samples.due(10.24) && samples.due(10.25), "refresh throttle");
}

// Opt-in AppKit probe. Default CTest never needs a display or a GPU.
static int desktop() {
    if (!MTLCreateSystemDefaultDevice() || !NSScreen.mainScreen) return 77;
    MetalStream stream(320, 180, MetalStream::Source::generated);
    auto window = stream.hostWindow();
    auto view = window.contentView;
    auto responder = window.firstResponder;
    auto count = view.layer.sublayers.count;
    {
        Hud hud(stream);
        hud.refresh();
        check(view.layer.sublayers.count == count, "enabled by default");
        hud.visible(true);
        hud.visible(true);
        auto layer = view.layer.sublayers.lastObject;
        check(view.layer.sublayers.count == count + 1, "duplicate HUD");
        check(window.firstResponder == responder && [view hitTest:NSMakePoint(25, view.bounds.size.height - 25)] == view,
              "HUD intercepted input");
        auto label = (CATextLayer *)layer.sublayers.firstObject;
        check([[(NSAttributedString *)label.string string] isEqualToString:@"GENERATED"], "unlabeled overlay");
        [window setContentSize:NSMakeSize(300, 240)];
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.3]];
        hud.refresh();
        check(!layer.hidden && CGRectContainsRect(view.bounds, layer.frame), "HUD exceeds resized view");
        hud.visible(false);
        check(view.layer.sublayers.count == count, "HUD still attached");
        hud.visible(true);
    }
    check(view.layer.sublayers.count == count, "HUD survived destruction");
    return 0;
}

int main(int argc, char **argv) try {
    measurements();
    if (argc == 2 && std::string_view(argv[1]) == "--window") {
        @autoreleasepool { return desktop(); }
    }
    return argc == 1 ? 0 : 2;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
