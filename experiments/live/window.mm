#if !__has_feature(objc_arc)
#error "Interactive presentation requires ARC"
#endif
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>
#include "window.hpp"
#include "renderer_build.hpp"
#include <array>
#include <chrono>
#include <cstdio>

namespace {
using namespace ps5::runtime::live_profile;
using Clock = std::chrono::steady_clock;
uint64_t ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

// The same packed RGBA8 allocation used for guest writeback is bound as a
// read-only Metal buffer. No staging texture, CPU downsampling or file I/O.
constexpr auto program = R"(
#include <metal_stdlib>
using namespace metal;
vertex float4 screen(uint index [[vertex_id]]) {
    return float4(index == 1 ? 3 : -1, index == 2 ? 3 : -1, 0, 1);
}
fragment float4 show(float4 p [[position]], device const uchar4* pixels [[buffer(0)]],
                     constant uint4& dims [[buffer(1)]]) {
    float2 scale = float2(dims.zw) / float2(dims.xy);
    float2 source = (p.xy - 0.5 * float2(dims.zw)) / min(scale.x, scale.y) + 0.5 * float2(dims.xy);
    if (any(source < 0.0) || any(source >= float2(dims.xy))) return float4(0, 0, 0, 1);
    uint2 xy = uint2(source);
    return float4(float3(pixels[xy.y * dims.x + xy.x].rgb) / 255.0, 1.0);
}
)";

struct Presenter final : Window, std::enable_shared_from_this<Presenter> {
    CAMetalLayer* layer = [CAMetalLayer layer];
    id<MTLCommandQueue> queue;
    id<MTLRenderPipelineState> pipeline;
    dispatch_queue_t encoder = dispatch_queue_create("live.display", DISPATCH_QUEUE_SERIAL);
    static constexpr int capacity = 2;
    dispatch_semaphore_t slots = dispatch_semaphore_create(capacity);
    std::atomic<uint64_t> submitted{}, failed{}, completed{};
    std::atomic<uint64_t> dropped_occluded{}, dropped_closed{}, dropped_backpressure{}, dropped_no_drawable{};
    std::atomic<uint64_t> runtime_us{UINT64_MAX};
    std::atomic<uint64_t> cpu_us{}, gpu_us{}, enqueue_ns{}, encode_ns{}, wait_ns{}, blit_ns{}, hud_ns{};
    std::atomic<uint64_t> over_budget{}, sampled{}, gpu_samples{}, gpu_over{};
    std::atomic<bool> visible{true};
    // Fixed space, 10 us buckets, saturated at 10 ms. Written only on the
    // serial presentation queue and read once after that queue drains.
    std::array<uint64_t,1001> wall{};
    uint64_t first_ns{};


    bool setup() {
        auto device = MTLCreateSystemDefaultDevice();
        queue = [device newCommandQueue];
        layer.device = device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.maximumDrawableCount = 3;
        layer.allowsNextDrawableTimeout = YES;
        NSError* error = nil;
        auto lib = [device newLibraryWithSource:[NSString stringWithUTF8String:program] options:nil error:&error];
        if (!lib || !queue) { NSLog(@"Display setup failed %@", error); return false; }
        auto desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [lib newFunctionWithName:@"screen"];
        desc.fragmentFunction = [lib newFunctionWithName:@"show"];
        desc.colorAttachments[0].pixelFormat = layer.pixelFormat;
        pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!pipeline) NSLog(@"Display pipeline failed %@", error);
        return pipeline != nil;
    }

    void present(DisplayFrame frame, uint32_t seq, uint64_t cpu, uint64_t gpu,
                 std::optional<uint64_t> runtime) override {
        const auto begin = ns();
        if (!first_ns) first_ns = begin;
        submitted = seq;
        runtime_us = runtime.value_or(UINT64_MAX);
        cpu_us = cpu;
        gpu_us = gpu;
        if (!can_encode()) return;
        if (dispatch_semaphore_wait(slots, DISPATCH_TIME_NOW)) {
            ++dropped_backpressure;
            return;
        }
        auto owner = shared_from_this();
        dispatch_async(encoder, ^{
            @autoreleasepool {
                if (!owner->encode(frame)) dispatch_semaphore_signal(owner->slots);
            }
        });
        enqueue_ns += ns() - begin;
    }

    bool can_encode() {
        if (closed) { ++dropped_closed; return false; }
        if (!visible) { ++dropped_occluded; return false; }
        return true;
    }

    bool encode(const DisplayFrame& frame) {
        const auto begin = ns();
        auto buffer = (__bridge id<MTLBuffer>)frame.buffer.get();
        if (!buffer || buffer.device != layer.device || !frame.width || !frame.height ||
            frame.offset > buffer.length || frame.width > (buffer.length - frame.offset) / frame.height / 4) {
            ++failed; return false;
        }
        if (!can_encode()) return false;
        const auto start = ns();
        id<CAMetalDrawable> drawable = [layer nextDrawable];
        auto waited = ns() - start;
        wait_ns += waited;
        if (!drawable) { ++dropped_no_drawable; return false; }
        if (!can_encode()) return false;
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = drawable.texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto command = [queue commandBuffer];
        if (const auto* build = renderer_build())
            command.label = build->label() == "Scanout" ? @"Scanout" : @"Present";
        auto render = [command renderCommandEncoderWithDescriptor:pass];
        if (!render) { ++failed; return false; }
        const uint32_t dims[]{frame.width, frame.height, uint32_t(drawable.texture.width), uint32_t(drawable.texture.height)};
        [render setRenderPipelineState:pipeline];
        [render setFragmentBuffer:buffer offset:frame.offset atIndex:0];
        [render setFragmentBytes:dims length:sizeof(dims) atIndex:1];
        [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [render endEncoding];
        auto owner = shared_from_this();
        auto lease = frame.buffer;
        [drawable addPresentedHandler:^(id<MTLDrawable> d) {
            if (d.presentedTime > 0 && ++owner->shown == 1) {
                dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                    std::fputs("WINDOW first_presented=1\n", stderr);
                });
            }
        }];
        [command addCompletedHandler:^(id<MTLCommandBuffer> c) {
            // ARC retains the Metal object, the lease also prevents pool reuse.
            (void)lease;
            if (c.status != MTLCommandBufferStatusCompleted) ++owner->failed;
            else {
                ++owner->completed;
                if (c.GPUEndTime > c.GPUStartTime) {
                    const auto duration = uint64_t((c.GPUEndTime - c.GPUStartTime) * 1e9);
                    owner->blit_ns += duration;
                    ++owner->gpu_samples;
                    if (duration >= 2000000) ++owner->gpu_over;
                }
            }
            dispatch_semaphore_signal(owner->slots);
        }];
        [command presentDrawable:drawable];
        [command commit];
        const auto total = ns() - begin;
        ++wall[std::min<size_t>(wall.size()-1, (total + 9999) / 10000)];
        encode_ns += total - waited;
        if (total >= 2000000) ++over_budget;
        ++sampled;
        return true;
    }

    void report() {
        // Both the producer and encoder have drained. Each drop has one cause.
        const auto dropped = dropped_occluded + dropped_closed + dropped_backpressure + dropped_no_drawable;
        const auto count = std::max<uint64_t>(1, sampled);
        uint64_t accum = 0;
        size_t p95 = 0;
        for (; p95 < wall.size(); ++p95) {
            accum += wall[p95];
            if (accum * 100 >= sampled * 95) break;
        }
        std::fprintf(stderr, "WINDOW fps=%.2f encode_wait_p95_us=%zu frames=%llu shown=%llu completed=%llu dropped=%llu failed=%llu "
                     "enqueue_us=%.2f encode_us=%.2f drawable_wait_us=%.2f hud_us=%.2f "
                     "display_gpu_us=%.2f display_gpu_ge_2ms=%llu encode_with_wait_ge_2ms=%llu shader_stalls=%llu stall_ms=%.2f "
                     "dropped_occluded=%llu dropped_closed=%llu dropped_backpressure=%llu dropped_no_drawable=%llu\n",
                     first_ns ? shown*1e9/(ns()-first_ns) : 0., p95*10,
                     submitted.load(), shown.load(), completed.load(), dropped, failed.load(),
                     enqueue_ns / (1000. * count), encode_ns / (1000. * count), wait_ns / (1000. * count),
                     hud_ns / (1000. * count), blit_ns / (1000. * std::max<uint64_t>(1, gpu_samples)), gpu_over.load(),
                     over_budget.load(), stalls.load(), stall_us / 1000.,
                     dropped_occluded.load(), dropped_closed.load(), dropped_backpressure.load(), dropped_no_drawable.load());
    }
};

constexpr std::array<unsigned,128> keymap = [] {
    std::array<unsigned,128> keys{};
    keys[123] = keys[0] = 128;
    keys[124] = keys[2] = 32;
    keys[125] = keys[1] = 64;
    keys[126] = keys[13] = 16;
    keys[49] = keys[36] = keys[6] = 16384;
    keys[7] = 8192; keys[8] = 32768; keys[9] = 4096; keys[53] = 8;
    return keys;
}();
}

@interface LiveView : NSView<NSWindowDelegate> {
@public
    std::shared_ptr<Presenter> state;
    std::array<bool,128> held;
    NSTextField* hud;
    uint64_t last, shown;
    double fps;
}
@end
@implementation LiveView
- (BOOL)acceptsFirstResponder { return YES; }
- (void)publish:(BOOL)reset {
    uint32_t buttons = 0;
    for (size_t i=0; i<held.size(); ++i) if (held[i]) buttons |= keymap[i];
    state->pad->publish(window_pad_input(buttons), reset);
}
- (void)keyDown:(NSEvent*)event {
    if (event.modifierFlags & NSEventModifierFlagCommand) { [super keyDown:event]; return; }
    auto i = event.keyCode;
    if (i < held.size() && keymap[i] && !event.isARepeat && !held[i]) {
        held[i]=true; [self publish:NO];
    }
}
- (void)keyUp:(NSEvent*)event {
    auto i = event.keyCode;
    if (i < held.size() && held[i]) { held[i]=false; [self publish:NO]; }
}
- (void)resetPad {
    held.fill(false);
    [self publish:YES];
}
- (void)windowDidResignKey:(NSNotification*)notification {
    [self resetPad];
}
- (void)windowWillClose:(NSNotification*)notification {
    state->closed = true;
    [self resetPad];
}
- (void)layoutPreview {
    // Bound preview bandwidth above the HUD. The shader fits each guest
    // frame to the actual drawable, including during live resize.
    const auto width = self.bounds.size.width, height = self.bounds.size.height - 54;
    if (width < 1 || height < 1) return;
    const auto scale = std::min({1., 960. / width, 540. / height});
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    state->layer.frame = CGRectMake(0, 54, width, height);
    state->layer.drawableSize = CGSizeMake(std::max(1., round(width * scale)),
                                          std::max(1., round(height * scale)));
    [CATransaction commit];
}
- (void)windowDidResize:(NSNotification*)notification { [self layoutPreview]; }
- (void)windowDidChangeOcclusionState:(NSNotification*)notification {
    state->visible = (self.window.occlusionState & NSWindowOcclusionStateVisible) != 0;
}
- (void)updateHUD {
    const auto now = ns(), count = state->shown.load();
    if (!last || now-last >= 1000000000) {
        fps = last ? (count-shown)*1e9/(now-last) : 0;
        last=now; shown=count;
    }
    auto start = state->stall_start_ns.load();
    auto ms = [](uint64_t us){return us ? [NSString stringWithFormat:@"%.2f ms",us/1000.] : @"—";};
    NSString* status = !state->submitted ? @"Starting" : @"Live";
    if (start) status = [NSString stringWithFormat:@"Shader %.1fs",now>start ? (now-start)/1e9 : 0.];
    NSString* audio = @"Muted";
    switch (state->audio.load()) {
        case Window::Audio::muted: break;
        case Window::Audio::buffering: audio = @"Audio pending"; break;
        case Window::Audio::playing: audio = @"Stereo 48 kHz"; break;
        case Window::Audio::unavailable: audio = @"Audio unavailable"; break;
    }
    const auto runtime = state->runtime_us.load();
    NSString* extra = runtime == UINT64_MAX ? @"" :
        [NSString stringWithFormat:@"   Runtime %.2f ms", runtime / 1000.];
    hud.stringValue = [NSString stringWithFormat:@"%@   %.1f FPS   Guest CPU %@%@   GPU %@   Shader stalls %llu / %.2fs   Frame %llu   %@",
        status, fps, ms(state->cpu_us), extra, ms(state->gpu_us), state->stalls.load(),
        state->stall_us/1e6, state->submitted.load(), audio];
    state->hud_ns += ns()-now;
}
@end

namespace ps5::runtime::live_profile {
int run_window(std::function<int(Window&)> launch) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        NSScreen* screen = nil;
        for (NSScreen* s in NSScreen.screens) {
            auto id_ = [s.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
            if (CGDisplayIsBuiltin(id_) && !CGDisplayIsInMirrorSet(id_)) { screen = s; break; }
        }
        if (!screen) screen = NSScreen.mainScreen;
        const auto area = screen.visibleFrame;
        const auto width = floor(std::min({1280.,area.size.width-32,(area.size.height-130)*16/9})/16)*16;
        const auto height = width*9/16;
        if (width < 320) return 2;
        auto state = std::make_shared<Presenter>();
        if (!state->setup()) return 2;
        state->layer.magnificationFilter = kCAFilterNearest;
        auto box = NSMakeRect(0,0,width,height+54);
        NSWindow* __attribute__((objc_precise_lifetime)) win = [[NSWindow alloc] initWithContentRect:box styleMask:NSWindowStyleMaskTitled |
            NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
            backing:NSBackingStoreBuffered defer:NO screen:screen];
        win.releasedWhenClosed = NO;
        win.contentMinSize = NSMakeSize(320, 180 + 54);
        win.title = @"PS5 Runner   •   Interactive Metal";
        auto view = [[LiveView alloc] initWithFrame:box];
        view->state = state;
        __weak LiveView* weakView = view;
        state->reset_pad = [weakView] {
            // The guest worker waits for the sole AppKit writer to publish
            // its neutral reset. A key still held must be released first.
            LiveView* current = weakView;
            if (!current) return false;
            if ([NSThread isMainThread]) [current resetPad];
            else dispatch_sync(dispatch_get_main_queue(), ^{ [current resetPad]; });
            return true;
        };
        view.wantsLayer = YES;
        view.layer.backgroundColor = NSColor.blackColor.CGColor;
        [view.layer addSublayer:state->layer];
        [view layoutPreview];
        auto label = ^(double y, NSString* text, NSColor* color) {
            auto field = [NSTextField labelWithString:text];
            field.autoresizingMask = NSViewWidthSizable;
            field.frame = NSMakeRect(14,y,width-28,21);
            field.font = [NSFont monospacedDigitSystemFontOfSize:14 weight:NSFontWeightMedium];
            field.textColor = color;
            [view addSubview:field];
            return field;
        };
        view->hud = label(27,@"Starting Metal…",NSColor.systemTealColor);
        label(4,@"Arrows / WASD   Move       Space / Return / Z   Confirm or jump       X   Back       C / V   Actions       Esc   Options",NSColor.whiteColor);
        win.contentView = view;
        win.delegate = view;
        [win setFrameOrigin:NSMakePoint(NSMidX(area)-win.frame.size.width/2, NSMidY(area)-win.frame.size.height/2)];
        [win makeKeyAndOrderFront:nil];
        [win makeFirstResponder:view];
        [NSApp activateIgnoringOtherApps:YES];
        NSTimer* timer = [NSTimer scheduledTimerWithTimeInterval:0.25 repeats:YES block:^(NSTimer*){[view updateHUD];}];
        __block int status = 1;
        NSThread* thread = [[NSThread alloc] initWithBlock:^{
            @autoreleasepool {
                int result = launch(*state);
                // Drain off the main thread, while AppKit can still display.
                dispatch_sync(state->encoder, ^{});
                for (int i = 0; i < Presenter::capacity; ++i)
                    dispatch_semaphore_wait(state->slots, DISPATCH_TIME_FOREVER);
                // All commands have finished. Balance the drain before ARC
                // releases the semaphore when the window closes.
                for (int i = 0; i < Presenter::capacity; ++i)
                    dispatch_semaphore_signal(state->slots);
                for (int i=0; i<100 && !state->closed && state->shown < state->completed; ++i)
                    [NSThread sleepForTimeInterval:0.002];
                dispatch_async(dispatch_get_main_queue(), ^{
                    status = result;
                    [NSApp stop:nil];
                    [NSApp postEvent:[NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSZeroPoint
                        modifierFlags:0 timestamp:0 windowNumber:0 context:nil subtype:0 data1:0 data2:0] atStart:NO];
                });
            }
        }];
        thread.stackSize = 16*1024*1024;
        thread.qualityOfService = NSQualityOfServiceUserInitiated;
        // Keep cache validation and emulation responsive if the user switches
        // windows. Occlusion still suppresses presentation and idle sleep is allowed.
        id activity = [NSProcessInfo.processInfo beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep
                                                                  reason:@"Running an interactive Metal session"];
        // Commit the layer before a fast guest can submit its only frame.
        [CATransaction flush];
        dispatch_async(dispatch_get_main_queue(), ^{ [thread start]; });
        [NSApp run];
        [NSProcessInfo.processInfo endActivity:activity];
        [timer invalidate];
        if (!state->closed) [win close];
        win.delegate = nil;
        state->report();
        return status;
    }
}
}
