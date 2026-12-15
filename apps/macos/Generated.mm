#import <AppKit/AppKit.h>
#import "macos/metal_stream.h"
#include "samples.hpp"

#include <cstdio>
#include <string_view>

using namespace ps5::macos;
using namespace std::chrono;

// Standalone generated workload. No external inputs, guest session or display
// queue. Upload each independently checked image once and reuse it read-only.
@interface GeneratedDemo : NSObject
- (int)run:(BOOL)probe;
@end

@implementation GeneratedDemo {
    std::unique_ptr<MetalStream> _stream;
    id<MTLTexture> _textures[2];
    uint64_t _sequence, _shown;
    BOOL _paused, _probe;
    int _result;
    steady_clock::time_point _deadline;
}

- (void)togglePause:(NSMenuItem *)sender {
    _paused = !_paused;
    _stream->window().keyboard()->reset();
    sender.title = _paused ? @"Resume" : @"Pause";
}

- (void)finish:(NSString *)error {
    if (error) {
        fprintf(stderr, "Generated Metal demo: %s\n", error.UTF8String);
        _result = 1;
    }
    [NSApp stop:nil];
    // A timer can stop the loop while AppKit is still waiting for an event.
    [NSApp postEvent:[NSEvent otherEventWithType:NSEventTypeApplicationDefined
        location:NSZeroPoint modifierFlags:0 timestamp:0 windowNumber:0
        context:nil subtype:0 data1:0 data2:0] atStart:YES];
}

- (void)tick:(NSTimer *)timer {
    if (!_stream->pump()) return [self finish:_probe ? @"closed during probe" : nil];
    while (auto receipt = _stream->retire()) {
        if (receipt->error) {
            if (std::string_view(receipt->error) == "drawable_dropped") continue;
            return [self finish:@(receipt->error)];
        }
        ++_shown;
    }
    if (_probe) {
        if (_shown >= 120) return [self finish:nil];
        if (steady_clock::now() >= _deadline) return [self finish:@"presentation timeout"];
    }
    if (_paused) return;
    const auto next = _sequence + 1;
    // Alternate gain once a second at 60 Hz. Sequence numbers are local
    // presentation attempts and never passed off as guest fences.
    FrameId key{_stream->session(), next, 1, unsigned(next % 2)};
    if (!_stream->submit(key, _textures[(_sequence / 60) % 2])) return;
    _sequence = next;
    _stream->complete(key);
    _stream->flip(key);
}

- (int)run:(BOOL)probe {
    _probe = probe;
    DisplayFrame images[2]{};
    for (unsigned i = 0; i < 2; ++i)
        if (int rc = synthetic_frame(i != 0, images[i])) return rc;
    if (!NSScreen.mainScreen) return 77;
    _stream = std::make_unique<MetalStream>(32, 32, MetalStream::Source::generated);
    auto descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
        width:32 height:32 mipmapped:NO];
    descriptor.storageMode = MTLStorageModeShared;
    for (unsigned i = 0; i < 2; ++i) {
        auto device = _stream->device();
        _textures[i] = [device newTextureWithDescriptor:descriptor];
        if (!_textures[i]) return 1;
        std::array<uint8_t, 4096> pixels{};
        copy_bgra({32, 32, 128, PixelFormat::rgba8, images[i].rgba}, pixels);
        [_textures[i] replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0
                         withBytes:pixels.data() bytesPerRow:128];
    }
    auto main = [NSMenu new];
    auto item = [main addItemWithTitle:@"Demo" action:NULL keyEquivalent:@""];
    auto menu = [NSMenu new];
    [menu addItemWithTitle:@"Pause" action:@selector(togglePause:) keyEquivalent:@"p"].target = self;
    [menu addItemWithTitle:@"Quit" action:@selector(closeDemo:) keyEquivalent:@"q"].target = self;
    item.submenu = menu;
    NSApp.mainMenu = main;
    _deadline = steady_clock::now() + seconds(10);
    auto timer = [NSTimer scheduledTimerWithTimeInterval:1.0 / 60 target:self
                      selector:@selector(tick:) userInfo:nil repeats:YES];
    [NSApp run];
    [timer invalidate];
    _stream->stop();
    printf("Generated Metal demo: %llu presentations confirmed\n", (unsigned long long)_shown);
    return _result;
}

- (void)closeDemo:(id)sender {
    [self finish:_probe ? @"interrupted" : nil];
}
@end

int main(int argc, char **argv) try {
    if (argc > 2 || (argc == 2 && std::string_view(argv[1]) != "--probe")) return 2;
    @autoreleasepool {
        return [[GeneratedDemo new] run:argc == 2];
    }
} catch (const std::exception& error) {
    fprintf(stderr, "Generated Metal demo: %s\n", error.what());
    return 1;
}
