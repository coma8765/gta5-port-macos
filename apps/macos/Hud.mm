#import "Hud.h"
#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#include <mach/mach.h>

namespace ps5::macos {
void hud_detail::Samples::completed(double seconds) {
    ++completed_count;
    gpu_ms.reset();
    if (seconds > 0 && std::isfinite(seconds)) gpu_ms = seconds * 1000;
}

void hud_detail::Samples::presented(uint64_t input_us, double seconds) {
    latency_ms.reset();
    const auto elapsed = seconds - double(input_us) / 1'000'000;
    if (input_us && elapsed >= 0 && std::isfinite(elapsed)) latency_ms = elapsed * 1000;
}

bool hud_detail::Samples::due(double now) {
    if (now < next_update) return false;
    next_update = now + 0.25;
    return true;
}

namespace {
NSString *duration(std::optional<double> ms) {
    return ms ? [NSString stringWithFormat:@"%.2f ms", *ms] : @"—";
}

NSString *footprint() {
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count)
            != KERN_SUCCESS || count < TASK_VM_INFO_REV1_COUNT)
        return @"—";
    return [NSString stringWithFormat:@"%.1f MiB", info.phys_footprint / 1048576.0];
}
}

// Sibling layers leave the input responder and the original texture intact.
// No new views or tracking areas can intercept clicks or key events.
struct Hud::Panel {
    CALayer *root = [CALayer layer];
    std::array<CATextLayer *, 6> values{};
    static constexpr CGFloat width = 312, height = 144;

    Panel() {
        root.bounds = CGRectMake(0, 0, width, height);
        root.anchorPoint = CGPointMake(0, 1);
        root.autoresizingMask = kCALayerMinYMargin | kCALayerMaxXMargin;
        root.backgroundColor = [NSColor colorWithSRGBRed:0.04 green:0.07 blue:0.11 alpha:0.92].CGColor;
        root.cornerRadius = 11;
        root.borderWidth = 0.5;
        root.borderColor = [NSColor colorWithWhite:1 alpha:0.24].CGColor;
        auto accent = [NSColor colorWithSRGBRed:0.42 green:0.94 blue:0.80 alpha:1];
        auto muted = [NSColor colorWithWhite:0.8 alpha:1];
        NSArray *labels = @[@"GENERATED", @"p50 / p95 / p99", @"GPU completed",
                            @"Input to display", @"Drops / errors", @"App footprint"];
        for (size_t i = 0; i < values.size(); ++i) {
            const CGFloat y = height - 30 - i * 21;
            auto label = [CATextLayer layer];
            label.frame = CGRectMake(13, y, 106, 18);
            label.string = [[NSAttributedString alloc] initWithString:labels[i] attributes:@{
                NSFontAttributeName: [NSFont systemFontOfSize:12 weight:i ? NSFontWeightRegular : NSFontWeightBold],
                NSForegroundColorAttributeName: i ? muted : accent
            }];
            [root addSublayer:label];
            auto value = [CATextLayer layer];
            value.frame = CGRectMake(119, y, width - 132, 18);
            value.alignmentMode = kCAAlignmentRight;
            value.truncationMode = kCATruncationEnd;
            [root addSublayer:value];
            values[i] = value;
        }
    }

    ~Panel() { [root removeFromSuperlayer]; }

    void update(NSWindow *window, const FrameStats& stats, const hud_detail::Samples& samples) {
        const auto size = window.contentView.bounds.size;
        const CGFloat fit = std::min({1.0, (size.width - 24) / width, (size.height - 24) / height});
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        root.hidden = fit < 0.65;
        root.position = CGPointMake(12, size.height - 12);
        root.affineTransform = CGAffineTransformMakeScale(std::max(0.65, fit), std::max(0.65, fit));
        for (CALayer *layer in root.sublayers) layer.contentsScale = window.backingScaleFactor;
        NSArray *rows = @[
            stats.intervals ? [NSString stringWithFormat:@"%.1f FPS", stats.fps] : @"— FPS",
            stats.intervals ? [NSString stringWithFormat:@"%.1f / %.1f / %.1f ms",
                               stats.median_ms, stats.p95_ms, stats.p99_ms] : @"—",
            [NSString stringWithFormat:@"%llu   ·   %@", samples.completed_count, duration(samples.gpu_ms)],
            duration(samples.latency_ms),
            [NSString stringWithFormat:@"%llu / %llu", stats.dropped, stats.errors],
            footprint()
        ];
        for (size_t i = 0; i < values.size(); ++i) {
            values[i].string = [[NSAttributedString alloc] initWithString:rows[i] attributes:@{
                NSFontAttributeName: [NSFont monospacedDigitSystemFontOfSize:12 weight:NSFontWeightMedium],
                NSForegroundColorAttributeName: NSColor.whiteColor
            }];
        }
        [CATransaction commit];
    }
};

Hud::Hud(MetalStream& stream) : stream(stream) {}
Hud::~Hud() = default;

void Hud::visible(bool enabled) {
    if (!enabled) {
        panel.reset();
    } else if (!panel) {
        panel = std::make_unique<Panel>();
        [stream.hostWindow().contentView.layer addSublayer:panel->root];
        samples.next_update = 0;
        refresh();
    }
}

void Hud::completed(double seconds) { samples.completed(seconds); }
void Hud::presented(uint64_t input_us, double seconds) { samples.presented(input_us, seconds); }

void Hud::refresh() {
    if (!panel || !samples.due(CACurrentMediaTime())) return;
    panel->update(stream.hostWindow(), stream.stats(), samples);
}
}
