#import <AppKit/AppKit.h>
#import <QuartzCore/CAMetalLayer.h>
#include "scoped_readback.hpp"
#include "services/video_attribute.hpp"
#include "window_frame.hpp"
#include <array>
#include <cstdio>
#include <thread>

using namespace ps5;
using namespace ps5::runtime::live_profile;
using namespace std::chrono_literals;

@interface NSView (LiveHUDTest)
- (void)updateHUD;
@end

namespace {
NSWindow* live_window() {
    for (NSWindow* window in NSApp.windows)
        if (window.visible && [window.contentView isKindOfClass:NSClassFromString(@"LiveView")])
            return window;
    return nil;
}

// A generated guest registration uses two tiled BGRA slots. Exercise
// retirement and scanout from guest memory, including reuse after submit.
struct Guest {
    static constexpr uint64_t base = 0x9000000000, tile = 65536;
    std::unique_ptr<cpu::Engine> engine = cpu::unicorn();
    services::ScopedMap mappings;
    ScopedVideo video;
    ScopedReadback readback;
    QueueCompletion queue{2};
    uint32_t sequence{};

    Guest() {
        constexpr uint64_t slot = 0x100000, stack = slot + 24, attr = slot + 64, entries = slot + 160;
        engine->map(slot, 0x4000, 6);
        auto store = [&](uint64_t address, auto value) {
            engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
        };
        auto owned = [](uint64_t, uint64_t) { return true; };
        for (auto offset : {uint64_t{0}, tile}) {
            store(slot, base + offset);
            if (mappings.map(*engine, {.rdi=slot, .rsi=tile, .rdx=0x32, .rcx=0x10, .r8=offset}, owned, owned))
                throw std::runtime_error("window_test_map");
        }
        auto call = [&](std::string_view nid, const cpu::Registers& args) {
            return video.dispatch(*engine, mappings, nid, args);
        };
        store(stack + 8, std::array<uint64_t, 2>{});
        store(entries, std::array<uint64_t, 8>{base, 0, 0, 0, base + tile});
        if (call(services::video_out_open_nid, {.rdi=255}) != 1 ||
            call(services::video_attribute_nid, {.rsp=stack, .rdi=attr, .rsi=0x8000000000000000ULL, .rcx=64, .r8=36}) ||
            call(services::video_buffers_nid, {.rsp=stack, .rdi=1, .rcx=entries, .r8=2, .r9=attr}))
            throw std::runtime_error("window_test_registration");
    }

    bool display(Window& window) {
        // Metal may report the previous drawable only when the next arrives.
        // Require more callbacks than all submissions before this resize.
        const auto before = sequence;
        for (unsigned i = 0; i < 25 && !window.closed; ++i) {
            struct Frame { uint32_t handle, index; uint64_t argument; };
            const Frame frame{1, sequence % 2, 0};
            const auto address = video.validate_render_wait(*engine, mappings, 1, frame.index);
            video.complete_graphics(queue, frame, sequence + 1, [&] {
                engine->write(address, std::vector<uint8_t>(tile, before ? 0xaa : 0x44));
            });
            output_scoped_flip(*engine, video, 1, frame.index, readback, true,
                [&](auto width, auto height, const auto& pixels) {
                    // Deterministic telemetry, independent of the host GPU speed.
                    window.present(make_window_frame(width, height, pixels), ++sequence,
                                   12340, before ? 0 : 5670, 890);
                });
            std::this_thread::sleep_for(100ms);
            if (window.shown > before) {
                __block bool matched = false;
                dispatch_sync(dispatch_get_main_queue(), ^{
                    NSView* view = live_window().contentView;
                    [view updateHUD];
                    for (NSView* child in view.subviews) {
                        if (![child isKindOfClass:NSTextField.class]) continue;
                        NSString* text = ((NSTextField*)child).stringValue;
                        if ([text containsString:@"Guest CPU 12.34 ms"] &&
                            [text containsString:@"Runtime 0.89 ms"] &&
                            [text containsString:(before ? @"GPU —" : @"GPU 5.67 ms")])
                            matched = true;
                    }
                });
                return matched;
            }
        }
        return false;
    }
};
}

int main() {
    unsetenv("PS5_SCOPED_READBACK_DIR");
    @autoreleasepool {
        for (int attempt = 0; attempt < 2; ++attempt) {
            int status = run_window([&](Window& window) {
                if (window.closed || window.shown || window.pad_source()().buttons) return 3;
                Guest guest;
                if (!guest.display(window)) return 4;
                __block bool resized = false;
                dispatch_sync(dispatch_get_main_queue(), ^{
                    NSWindow* host = live_window();
                    if (!(host.styleMask & NSWindowStyleMaskResizable)) return;
                    [host setContentSize:NSMakeSize(640, 480)];
                    for (CALayer* layer in host.contentView.layer.sublayers) {
                        if (![layer isKindOfClass:CAMetalLayer.class]) continue;
                        auto size = ((CAMetalLayer*)layer).drawableSize;
                        resized = CGSizeEqualToSize(size, CGSizeMake(640, 426)) &&
                                  CGSizeEqualToSize(layer.frame.size, size);
                    }
                });
                if (!resized || !guest.display(window)) return 5;
                // Exercise both user cancellation and automatic close on return.
                if (!attempt) {
                    dispatch_sync(dispatch_get_main_queue(), ^{ [live_window() performClose:nil]; });
                    if (!window.closed) return 6;
                }
                return 0;
            });
            if (status) {
                std::fprintf(stderr, "window lifecycle failed at step %d\n", status);
                return status;
            }
            if (live_window()) return 7;
        }
    }
}
