#if !__has_feature(objc_arc)
#error "Interactive presentation requires ARC"
#endif
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include "window.hpp"
#include "window_shader.hpp"
#include <array>
#include <chrono>
#include <cstdio>

namespace {
using namespace ps5::runtime::live_profile;
using Clock = std::chrono::steady_clock;
uint64_t ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

void log_receipt(const WindowReceipt& receipt) {
    std::fprintf(stderr,"WINDOW presented_seq=%u poll=%llu indexed_flip=%llu shared=%u\n",
                 receipt.sequence, receipt.poll, receipt.indexed_flip, unsigned(receipt.shared));
}

struct Presenter final : Window, std::enable_shared_from_this<Presenter> {
    CAMetalLayer* layer = [CAMetalLayer layer];
    id<MTLCommandQueue> queue;
    id<MTLRenderPipelineState> pipeline, texture_pipeline;
    dispatch_queue_t encoder = dispatch_queue_create("live.display", DISPATCH_QUEUE_SERIAL);
    dispatch_semaphore_t slots = dispatch_semaphore_create(2);
    std::atomic<uint64_t> submitted{}, shown{}, dropped{}, failed{}, completed{};
    std::atomic<uint64_t> cpu_us{}, gpu_us{}, enqueue_ns{}, encode_ns{}, wait_ns{}, blit_ns{}, hud_ns{};
    std::atomic<uint64_t> over_budget{}, sampled{}, gpu_samples{}, gpu_over{};
    std::atomic<bool> visible{true};
    // Fixed space, 10 us buckets, saturated at 10 ms. Written only on the
    // serial presentation queue and read once after that queue drains.
    std::array<uint64_t,1001> wall{};
    uint64_t first_ns{};


    bool setup(NSSize size, bool indexed) {
        auto device = MTLCreateSystemDefaultDevice();
        queue = [device newCommandQueue];
        layer.device = device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.drawableSize = size;
        layer.maximumDrawableCount = 3;
        layer.allowsNextDrawableTimeout = YES;
        NSError* error = nil;
        auto lib = [device newLibraryWithSource:[NSString stringWithUTF8String:window_shader] options:nil error:&error];
        if (!lib || !queue) { NSLog(@"Display setup failed %@", error); return false; }
        auto desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [lib newFunctionWithName:@"screen"];
        desc.fragmentFunction = [lib newFunctionWithName:@"show"];
        desc.colorAttachments[0].pixelFormat = layer.pixelFormat;
        pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!pipeline) { NSLog(@"Display pipeline failed %@", error); return false; }
        if (!indexed) return true;
        desc.fragmentFunction = [lib newFunctionWithName:@"showTexture"];
        texture_pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!texture_pipeline) NSLog(@"Texture display pipeline failed %@", error);
        return texture_pipeline != nil;
    }

    void present(DisplayFrame frame, uint32_t seq, uint64_t cpu, uint64_t gpu) override {
        const auto begin = ns();
        if (!first_ns) first_ns = begin;
        submitted = seq;
        cpu_us = cpu;
        gpu_us = gpu;
        if (!visible || closed || dispatch_semaphore_wait(slots, DISPATCH_TIME_NOW)) {
            ++dropped;
            return;
        }
        auto owner = shared_from_this();
        dispatch_async(encoder, ^{
            @autoreleasepool {
                if (!owner->encode(frame,seq)) dispatch_semaphore_signal(owner->slots);
            }
        });
        enqueue_ns += ns() - begin;
    }

    bool encode(const DisplayFrame& frame, uint32_t seq) {
        const auto begin = ns();
        if (frame.blank ? (frame.buffer || frame.texture || frame.offset || frame.width || frame.height)
                        : (!frame.width || !frame.height || bool(frame.buffer) == bool(frame.texture))) {
            ++failed; return false;
        }
        auto buffer = (__bridge id<MTLBuffer>)frame.buffer.get();
        auto texture = (__bridge id<MTLTexture>)frame.texture.get();
        if (texture) {
            if (!texture_pipeline || frame.offset || texture.device != layer.device ||
                texture.textureType != MTLTextureType2D || texture.pixelFormat != MTLPixelFormatBGRA8Unorm ||
                texture.width != frame.width || texture.height != frame.height || texture.sampleCount != 1 ||
                texture.framebufferOnly || texture.storageMode == MTLStorageModeMemoryless ||
                !(texture.usage & MTLTextureUsageShaderRead)) {
                ++failed; return false;
            }
        } else if (buffer && (buffer.device != layer.device || frame.offset > buffer.length ||
                   frame.width > (buffer.length - frame.offset) / frame.height / 4)) {
            ++failed; return false;
        }
        if (closed || !visible) { ++dropped; return false; }
        const auto start = ns();
        id<CAMetalDrawable> drawable = [layer nextDrawable];
        auto waited = ns() - start;
        wait_ns += waited;
        if (!drawable) { ++dropped; return false; }
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = drawable.texture;
        pass.colorAttachments[0].loadAction = frame.blank ? MTLLoadActionClear : MTLLoadActionDontCare;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0,0,0,1);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto command = [queue commandBuffer];
        auto render = [command renderCommandEncoderWithDescriptor:pass];
        if (!render) { ++failed; return false; }
        if (!frame.blank) {
            const uint32_t dims[]{frame.width, frame.height, uint32_t(drawable.texture.width), uint32_t(drawable.texture.height)};
            [render setRenderPipelineState:(texture ? texture_pipeline : pipeline)];
            if (texture) [render setFragmentTexture:texture atIndex:0];
            else [render setFragmentBuffer:buffer offset:frame.offset atIndex:0];
            [render setFragmentBytes:dims length:sizeof(dims) atIndex:1];
            [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [render endEncoding];
        auto owner = shared_from_this();
        auto lease = frame.texture ? frame.texture : frame.buffer;
        const auto receipt = WindowReceipt::for_texture(frame,seq);
        [drawable addPresentedHandler:^(id<MTLDrawable> d) {
            const auto time = d.presentedTime;
            if (receipt && receipt->presented(time)) log_receipt(*receipt);
            if (time > 0 && ++owner->shown == 1) {
                dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                    std::fputs("WINDOW first_presented=1\n", stderr);
                });
            }
        }];
        [command addCompletedHandler:^(id<MTLCommandBuffer> c) {
            // ARC retains the Metal object, the lease also prevents pool reuse.
            (void)lease;
            const bool success = c.status == MTLCommandBufferStatusCompleted;
            if (receipt && receipt->completed(success)) log_receipt(*receipt);
            if (!success) ++owner->failed;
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
        const auto count = std::max<uint64_t>(1, sampled);
        uint64_t accum = 0;
        size_t p95 = 0;
        for (; p95 < wall.size(); ++p95) {
            accum += wall[p95];
            if (accum * 100 >= sampled * 95) break;
        }
        std::fprintf(stderr, "WINDOW fps=%.2f encode_wait_p95_us=%zu frames=%llu shown=%llu completed=%llu dropped=%llu failed=%llu "
                     "enqueue_us=%.2f encode_us=%.2f drawable_wait_us=%.2f hud_us=%.2f "
                     "display_gpu_us=%.2f display_gpu_ge_2ms=%llu encode_with_wait_ge_2ms=%llu shader_stalls=%llu stall_ms=%.2f\n",
                     first_ns ? shown*1e9/(ns()-first_ns) : 0., p95*10,
                     submitted.load(), shown.load(), completed.load(), dropped.load(), failed.load(),
                     enqueue_ns / (1000. * count), encode_ns / (1000. * count), wait_ns / (1000. * count),
                     hud_ns / (1000. * count), blit_ns / (1000. * std::max<uint64_t>(1, gpu_samples)), gpu_over.load(),
                     over_budget.load(), stalls.load(), stall_us / 1000.);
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
- (void)windowDidResignKey:(NSNotification*)notification {
    held.fill(false); [self publish:YES];
}
- (void)windowWillClose:(NSNotification*)notification { state->closed = true; }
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
    hud.stringValue = [NSString stringWithFormat:@"%@   %.1f FPS    Guest CPU %@    GPU %@    Shader stalls %llu / %.2fs    Frame %llu    %@",
        status, fps, ms(state->cpu_us), ms(state->gpu_us), state->stalls.load(),
        state->stall_us/1e6, state->submitted.load(), audio];
    state->hud_ns += ns()-now;
}
@end

namespace ps5::runtime::live_profile {
int run_window(std::function<int(Window&)> launch, bool indexed) {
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
        // Keep the layer at window size while bounding display bandwidth on
        // Retina panels. This affects only the preview, never guest pixels.
        const auto preview = std::min(width, 960.);
        if (!state->setup(NSMakeSize(preview,preview*9/16), indexed)) return 2;
        state->layer.magnificationFilter = kCAFilterNearest;
        auto box = NSMakeRect(0,0,width,height+54);
        NSWindow* __attribute__((objc_precise_lifetime)) win = [[NSWindow alloc] initWithContentRect:box styleMask:NSWindowStyleMaskTitled |
            NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable backing:NSBackingStoreBuffered defer:NO screen:screen];
        win.releasedWhenClosed = NO;
        win.title = @"Interactive Metal";
        auto view = [[LiveView alloc] initWithFrame:box];
        view->state = state;
        view.wantsLayer = YES;
        view.layer.backgroundColor = NSColor.blackColor.CGColor;
        state->layer.frame = CGRectMake(0,54,width,height);
        [view.layer addSublayer:state->layer];
        state->layer.drawableSize = CGSizeMake(preview, preview*9/16);
        auto label = ^(double y, NSString* text, NSColor* color) {
            auto field = [NSTextField labelWithString:text];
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
                for (int i = 0; i < 2; ++i)
                    dispatch_semaphore_wait(state->slots, DISPATCH_TIME_FOREVER);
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
        [thread start];
        [NSApp run];
        [NSProcessInfo.processInfo endActivity:activity];
        [timer invalidate];
        state->report();
        return status;
    }
}
}
