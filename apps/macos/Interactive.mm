#import "Interactive.h"
#import <AppKit/AppKit.h>
#import "Hud.h"
#import "macos/controller.h"
#import "macos/metal_stream.h"
#import <QuartzCore/QuartzCore.h>

#include "Scene.hpp"
#include "Tone.hpp"

#include <csignal>
#include <cstdio>
#include <string_view>

using namespace ps5::macos;
#include "InteractiveStress.hpp"

namespace {
// The main thread owns all frame transitions. The serial producer queue
// touches only the renderer. Never return a texture to it before retirement.
enum class Phase { free, encoding, ready, presenting };

struct Slot {
    std::shared_ptr<BatchRenderer> renderer;
    FrameId key{};
    SceneState state;
    Phase phase{};
    id<MTLTexture> texture{};
};

struct Session {
    MetalStream stream{320, 180, MetalStream::Source::generated};
    const uint64_t id = stream.session();
    Scene scene{stream.window().keyboard()};
    Hud hud{stream};
    std::unique_ptr<Tone> tone;
    std::array<Slot, 2> slots;
    uint64_t queued{}, submitted{}, completed{}, nextDisplay{1};
    bool paused{}, pressing{}, moved{}, action{}, released{};

    explicit Session(bool audio) {
        for (auto& slot : slots) slot.renderer = std::make_shared<BatchRenderer>(stream.device());
        if (audio) tone = std::make_unique<Tone>();
    }

    ~Session() {
        if (tone) tone->stop();
        stream.stop();
    }

    Slot& slotFor(uint64_t sequence) { return slots[(sequence - 1) % slots.size()]; }

    void updateTitle() {
        auto title = paused ? @"Generated scene · Paused · ⌘P Resume"
                            : @"Generated scene · WASD or arrows to move · Space for action · ⌘P Pause";
        stream.hostWindow().title = [title stringByAppendingString:@" · ⌘R Restart · ⌘I Stats · ⌘. Stop"];
    }
};

int report(NSDictionary *fields, int code) {
    auto json = [NSJSONSerialization dataWithJSONObject:fields options:0 error:nil];
    if (!json || fwrite(json.bytes, 1, json.length, stdout) != json.length || puts("") < 0) return 1;
    return code;
}
}

@interface PS5Interactive : NSObject <NSApplicationDelegate>
- (BOOL)probeControllerResume;
- (int)runProbe:(BOOL)probe audio:(BOOL)audio hud:(BOOL)hud stress:(BOOL)stress;
@end

@implementation PS5Interactive {
    std::unique_ptr<Session> _session;
    std::unique_ptr<Stress> _stress;
    dispatch_queue_t _producer;
    NSMenuItem *_pause;
    BOOL _probe, _audio, _hud;
    BOOL _controllerResume;
    unsigned _restarts;
    NSString *_reason;
    NSDictionary *_stressResult;
    int _code;
}

- (void)finish:(NSString *)reason code:(int)code {
    if (_reason) return;
    // Sample before NSApp unwinds. Event-loop teardown can release the
    // last input view and hide the reference responsible for a timeout.
    if (_stress) _stressResult = _stress->metrics();
    _reason = reason;
    _code = code;
    [NSApp stop:nil];
    [NSApp postEvent:[NSEvent otherEventWithType:NSEventTypeApplicationDefined
        location:NSZeroPoint modifierFlags:0 timestamp:0 windowNumber:0
        context:nil subtype:0 data1:0 data2:0] atStart:YES];
}

- (void)stop:(id)sender {
    if (_stress && _stress->closing) {
        _stress->closed = true;
        return;
    }
    [self finish:_probe ? @"probe_interrupted" : @"stopped" code:_probe ? 1 : 0];
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)sender {
    [self stop:nil];
    return NSTerminateCancel; // Unwind the event loop and write the worker report.
}

- (void)togglePause:(id)sender {
    if (!_session || _reason) return;
    auto& s = *_session;
    s.paused = !s.paused;
    s.scene.resetInput();
    s.pressing = false;
    if (s.tone) s.tone->pause(s.paused);
    s.stream.interruptCadence();
    _pause.title = s.paused ? @"Resume" : @"Pause";
    s.updateTitle();
}

// Before the first frame, exercise a held action across both real pause
// transitions. The right stick changes the profile without moving the marker.
- (BOOL)probeControllerResume {
    auto& s = *_session;
    auto keys = s.stream.window().keyboard();
    auto adapter = [[PS5ControllerInput alloc] initWithKeyboard:keys];
    auto device = GCController.controllerWithExtendedGamepad;
    [adapter selectFrom:@[device]];
    auto profile = device.extendedGamepad;
    auto changed = profile.valueChangedHandler;
    if (!changed) return NO;
    auto press = [&](bool down) {
        [profile.buttonA setValue:down ? 1 : 0];
        changed(profile, profile.buttonA);
    };
    auto sample = [&] { return s.scene.step(uint64_t(CACurrentMediaTime() * 1e6)); };
    press(true);
    bool ok = sample().action;
    [self togglePause:nil];
    ok &= s.paused;
    [self togglePause:nil];
    ok &= !s.paused && !sample().action;
    [profile.rightThumbstick setValueForXAxis:1 yAxis:0];
    changed(profile, profile.rightThumbstick);
    ok &= keys->sample(0).right_x == 255 && !sample().action;
    press(false);
    ok &= !sample().action;
    press(true);
    ok &= sample().action;
    press(false);
    ok &= !sample().action;
    [adapter selectFrom:@[]];
    s.scene.resetInput();
    auto restored = sample();
    return ok && !restored.action && restored.x == 160 && restored.y == 90 &&
           !profile.valueChangedHandler && keys->sample(0).right_x == 128;
}

- (void)toggleHud:(NSMenuItem *)sender {
    _hud = !_hud;
    sender.state = _hud ? NSControlStateValueOn : NSControlStateValueOff;
    if (_session) _session->hud.visible(_hud);
}

- (void)installMenu {
    auto main = [NSMenu new];
    auto menu = [NSMenu new];
    [main addItemWithTitle:@"Generated Scene" action:NULL keyEquivalent:@""].submenu = menu;
    _pause = [menu addItemWithTitle:@"Pause" action:@selector(togglePause:) keyEquivalent:@"p"];
    _pause.target = self;
    [menu addItemWithTitle:@"Restart" action:@selector(restart:) keyEquivalent:@"r"].target = self;
    [menu addItemWithTitle:@"Stop" action:@selector(stop:) keyEquivalent:@"."].target = self;
    auto diagnostics = [menu addItemWithTitle:@"Performance" action:@selector(toggleHud:) keyEquivalent:@"i"];
    diagnostics.target = self;
    diagnostics.state = _hud ? NSControlStateValueOn : NSControlStateValueOff;
    auto fullscreen = [menu addItemWithTitle:@"Toggle Full Screen" action:@selector(toggleFullScreen:)
                               keyEquivalent:@"f"];
    fullscreen.keyEquivalentModifierMask = NSEventModifierFlagControl | NSEventModifierFlagCommand;
    [menu addItemWithTitle:@"Quit" action:@selector(stop:) keyEquivalent:@"q"].target = self;
    NSApp.mainMenu = main;
}

// No strong references to this worker or its session escape onto Metal or
// encoding queues. A stopped session abandons its renderer and texture set.
- (void)completed:(FrameId)key texture:(id<MTLTexture>)texture gpuSeconds:(double)seconds
            error:(NSString *)error {
    if (_reason || !_session || _session->id != key.session) return;
    auto& slot = _session->slotFor(key.sequence);
    if (slot.key != key || slot.phase != Phase::encoding) return;
    if (error || !texture) return [self finish:error ?: @"missing_texture" code:1];
    ++_session->completed;
    slot.phase = Phase::ready;
    slot.texture = texture;
    _session->hud.completed(seconds);
    if (_stress) _stress->retired[_restarts].texture = texture;
}

// Called only after a native batch was accepted. Its completion may be
// queued already, but cannot reach the slot until after restart.
- (void)stressAccepted:(FrameId)key {
    if (_reason || !_session || key.session != _session->id) return;
    if (_session->slotFor(key.sequence).phase != Phase::encoding)
        return [self finish:@"no_pending_submission" code:1];
    [self restart:nil];
}

- (void)hold:(FrameId)key texture:(id<MTLTexture>)texture seconds:(double)seconds error:(NSString *)error {
    if (_reason) return;
    if (!texture || error || _stress->texture)
        return [self finish:error ?: @"missing_delayed_texture" code:1];
    _stress->delayed = key;
    _stress->texture = texture;
    _stress->seconds = seconds;
}

- (void)encode:(FrameId)key state:(SceneState)state {
    bool delay = _stress && _restarts < Stress::cycles;
    std::weak_ptr<BatchRenderer> producer = _session->slots[key.slot].renderer;
    __weak PS5Interactive *worker = self;
    auto queue = _producer;
    dispatch_async(queue, ^{
        @autoreleasepool {
            auto renderer = producer.lock();
            if (!renderer) return;
            auto deliver = ^(id<MTLTexture> texture, double seconds, NSString *error) {
                // Metal can call back before submit returns. Publish admission
                // first, including for a completion that arrives immediately.
                dispatch_async(queue, ^{
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (delay) [worker hold:key texture:texture seconds:seconds error:error];
                        else [worker completed:key texture:texture gpuSeconds:seconds error:error];
                    });
                });
            };
            try {
                auto batch = Scene::batch(state);
                int result = batch->submit(*renderer, key.sequence,
                    ^(uint64_t token, id<MTLTexture> texture, double seconds, NSError *error) {
                        if (token != key.sequence) return deliver(nil, 0, @"wrong_render_token");
                        deliver(texture, seconds, error ? @"render_failed" : nil);
                    });
                if (result) return deliver(nil, 0, @"encode_failed");
                dispatch_async(dispatch_get_main_queue(), ^{
                    auto owner = worker;
                    if (!owner || !owner->_session || owner->_session->id != key.session) return;
                    ++owner->_session->submitted;
                    if (delay) [owner stressAccepted:key];
                });
            } catch (const ps5::gpu::Error& error) {
                deliver(nil, 0, @(error.reason));
            } catch (const std::exception& error) {
                deliver(nil, 0, @(error.what()));
            }
        }
    });
}

// Drive the same keyboard, channel and PadData reads as interactive mode.
// Mark a change observed only after its exact drawable was presented.
- (void)script:(uint64_t)sequence {
    auto keyboard = _session->stream.window().keyboard();
    switch (sequence) {
        case 10: keyboard->key(2, true); break;
        case 35: keyboard->key(2, false); break;
        case 45: keyboard->key(49, true); break;
        case 75: keyboard->key(49, false); break;
    }
}

- (void)produce {
    auto& s = *_session;
    auto sequence = s.queued + 1;
    auto& slot = s.slotFor(sequence);
    if (slot.phase != Phase::free) return;
    if (_probe && !_stress) [self script:sequence];
    slot.state = s.scene.step(uint64_t(CACurrentMediaTime() * 1e6));
    if (s.tone && slot.state.action && !s.pressing) s.tone->trigger();
    s.pressing = slot.state.action;
    slot.key = {s.id, sequence, slot.key.generation + 1, unsigned((sequence - 1) % s.slots.size())};
    slot.phase = Phase::encoding;
    s.queued = sequence;
    [self encode:slot.key state:slot.state];
}

- (void)retire:(Receipt)receipt {
    auto& s = *_session;
    auto key = receipt.id;
    auto& slot = s.slotFor(key.sequence);
    if (slot.key != key || slot.phase != Phase::presenting)
        return [self finish:@"wrong_receipt" code:1];
    if (receipt.error) {
        std::string_view reason(receipt.error);
        if (reason != "drawable_dropped" && reason != "drawable_unavailable")
            return [self finish:@(receipt.error) code:1];
    } else {
        if (slot.state.input_us) s.hud.presented(slot.state.input_us, receipt.presented);
        if (slot.state.x > 160) s.moved = true;
        if (s.moved && slot.state.action) s.action = true;
        if (s.action && !slot.state.action) s.released = true;
    }
    slot.texture = nil;
    slot.phase = Phase::free;
    // Enqueued before any subsequent encode on this same serial queue.
    std::weak_ptr<BatchRenderer> producer = slot.renderer;
    __weak PS5Interactive *worker = self;
    dispatch_async(_producer, ^{
        auto renderer = producer.lock();
        if (renderer && !renderer->retire(key.sequence)) {
            dispatch_async(dispatch_get_main_queue(), ^{
                auto owner = worker;
                if (owner && owner->_session && owner->_session->id == key.session)
                    [owner finish:@"retire_failed" code:1];
            });
        }
    });
}

// A pause spans display ticks. Exercise the actual pause and resume
// actions, then submit sequence one in the same slot on every restart.
- (void)stressTick {
    auto& s = *_session;
    auto& test = *_stress;
    if (s.queued || (_restarts && !test.texture)) return;
    auto keys = s.stream.window().keyboard();
    if (!s.paused) {
        auto& old = test.retired[_restarts];
        // Unused weak references must never count as released sessions.
        if (test.released() > _restarts) return [self finish:@"untracked_release" code:1];
        old.tracked = true;
        old.keyboard = keys;
        old.renderers = {s.slots[0].renderer, s.slots[1].renderer};
        if (!_controllerResume) return [self finish:@"stress_controller_resume" code:1];
        if (!test.inputs(s.stream, s.scene)) return [self finish:@"stress_input" code:1];
        [self togglePause:nil];
        if (test.released() > _restarts) return [self finish:@"early_release" code:1];
        if (!s.paused || keys->sample(8).buttons) return [self finish:@"stress_pause" code:1];
        return;
    }
    keys->key(49, true);
    [self togglePause:nil];
    [self produce];
    auto& first = s.slotFor(1);
    if (s.paused || first.state.action || keys->sample(9).buttons)
        return [self finish:@"stress_resume" code:1];
    ++test.resets;
    if (!_restarts) return;
    auto key = test.delayed;
    if (key.session == s.id || key.sequence != first.key.sequence || key.slot != first.key.slot ||
        key.generation != first.key.generation) return [self finish:@"wrong_collision" code:1];
    test.retired[_restarts - 1].texture = test.texture;
    [self completed:key texture:test.texture gpuSeconds:test.seconds error:nil];
    test.texture = nil;
    if (s.completed || first.texture || first.phase != Phase::encoding || s.stream.stats().presented)
        return [self finish:@"stale_completion" code:1];
    ++test.rejected;
}

- (void)stressClose {
    auto& test = *_stress;
    test.finalStats = _session->stream.stats();
    test.session = _session->id;
    test.submitted = _session->submitted;
    test.completed = _session->completed;
    test.closing = true;
    // Keep the host alive through the release check even if AppKit
    // would normally drop it. The stream owns the view teardown.
    test.closedWindow = _session->stream.hostWindow();
    [test.closedWindow close];
    if (!test.closed) return [self finish:@"no_close_callback" code:1];
    _session.reset();
    __weak PS5Interactive *worker = self;
    // AppKit and the GPU may retain a window or a resource past close.
    // Yield to both instead of waiting on the main thread. The process
    // timeout bounds this check even after the display link stops.
    [NSTimer scheduledTimerWithTimeInterval:0.05 repeats:YES block:^(NSTimer *timer) {
        auto owner = worker;
        if (!owner || owner->_reason) return [timer invalidate];
        if (owner->_stress->released() == Stress::cycles + 1) {
            [timer invalidate];
            [owner finish:@"stress_complete" code:0];
        }
    }];
}

- (void)tick {
    if (!_session || _reason) return;
    auto& s = *_session;
    try {
        if (_stress && (_restarts < Stress::cycles || !s.queued))
            return [self stressTick];
        while (auto receipt = s.stream.retire()) {
            [self retire:*receipt];
            if (_reason) return;
            if (_stress && s.stream.stats().presented >= 8) return [self stressClose];
            if (_probe && s.stream.stats().presented == 120) {
                if (!s.released) return [self finish:@"probe_input_missing" code:1];
                return [self finish:@"probe_complete" code:0];
            }
        }
        // A later renderer may finish first. Wait for its predecessor
        // without blocking AppKit or advancing the presentation sequence.
        auto& next = s.slotFor(s.nextDisplay);
        if (next.phase == Phase::ready && next.key.sequence == s.nextDisplay) {
            if (!s.stream.submit(next.key, next.texture)) return [self finish:@"submit_failed" code:1];
            s.stream.complete(next.key);
            s.stream.flip(next.key);
            next.phase = Phase::presenting;
            ++s.nextDisplay;
        }
        if (!s.stream.pump()) return [self stop:nil];
        s.hud.refresh();
        if (!s.paused) [self produce];
    } catch (const std::exception& e) {
        [self finish:@(e.what()) code:1];
    }
}

- (void)startSession {
    try {
        _session = std::make_unique<Session>(_audio);
        _pause.title = @"Pause";
        _session->updateTitle();
        _session->hud.visible(_hud);
        if (_probe) {
            _controllerResume = [self probeControllerResume];
            if (!_controllerResume) return [self finish:@"controller_resume_failed" code:1];
            auto window = _session->stream.hostWindow();
            window.level = NSFloatingWindowLevel;
            [window orderFrontRegardless];
        }
        __weak PS5Interactive *worker = self;
        const auto session = _session->id;
        _session->stream.pace(60, ^{
            auto owner = worker;
            if (owner && owner->_session && owner->_session->id == session) [owner tick];
        }, ^{
            auto owner = worker;
            if (owner && owner->_session && owner->_session->id == session) [owner stop:nil];
        });
    } catch (const std::exception& e) {
        [self finish:@(e.what()) code:1];
    }
}

- (void)restart:(id)sender {
    if (_reason || (_stress && sender)) return;
    _session.reset();
    ++_restarts;
    [self startSession];
}

- (int)runProbe:(BOOL)probe audio:(BOOL)audio hud:(BOOL)hud stress:(BOOL)stress {
    _probe = probe;
    if (stress) _stress = std::make_unique<Stress>();
    _audio = audio;
    _hud = hud;
    _producer = dispatch_queue_create("org.ps5probes.generated", DISPATCH_QUEUE_SERIAL);
    NSApp.delegate = self;
    [self installMenu];
    __weak PS5Interactive *worker = self;
    auto interrupt = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGINT, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(interrupt, ^{ [worker finish:@"cancelled" code:probe ? 1 : 0]; });
    dispatch_activate(interrupt);
    NSTimer *timeout = nil;
    if (probe) {
        timeout = [NSTimer timerWithTimeInterval:(_stress ? 40 : 15) repeats:NO block:^(NSTimer *) {
            [worker finish:@"presentation_timeout" code:1];
        }];
        [NSRunLoop.mainRunLoop addTimer:timeout forMode:NSRunLoopCommonModes];
    }
    @autoreleasepool { [self startSession]; }
    if (!_reason) [NSApp run];
    [timeout invalidate];
    dispatch_source_cancel(interrupt);
    FrameStats stats{};
    if (_session) stats = _session->stream.stats();
    else if (_stress) stats = _stress->finalStats;
    auto s = _session.get();
    auto result = @{
        @"source": @"generated", @"executed": @NO,
        @"status": _code ? @"fail" : @"pass", @"reason": _reason ?: @"stopped",
        @"session": @(s ? s->id : 0), @"restarts": @(_restarts),
        @"submitted": @(s ? s->submitted : 0), @"completed": @(s ? s->completed : 0),
        @"presented": @(stats.presented), @"dropped": @(stats.dropped), @"errors": @(stats.errors),
        @"fps": @(stats.fps), @"median_ms": @(stats.median_ms), @"p95_ms": @(stats.p95_ms),
        @"p99_ms": @(stats.p99_ms), @"hud": @(_hud),
        @"controller_resume": @(_controllerResume),
        @"moved": @(s && s->moved), @"action": @(s && s->action), @"released": @(s && s->released),
        @"audio": !_audio ? @"off" : s && s->tone && s->tone->failed() ? @"failed" : @"requested"
    };
    _session.reset();
    NSApp.delegate = nil;
    if (_stress) {
        NSMutableDictionary *fields = result.mutableCopy;
        [fields addEntriesFromDictionary:(_stressResult ?: _stress->metrics())];
        if (_stress->closed) {
            fields[@"session"] = @(_stress->session);
            fields[@"submitted"] = @(_stress->submitted);
            fields[@"completed"] = @(_stress->completed);
        }
        return report(fields, _code);
    }
    return report(result, _code);
}
@end

int runGenerated(NSArray<NSString *> *arguments) {
    const bool stress = [arguments[1] isEqual:@"--generated-stress"];
    const bool probe = stress || [arguments[1] isEqual:@"--generated-probe"];
    const bool audio = !probe && [arguments containsObject:@"--audio"];
    const bool hud = !stress && [arguments containsObject:@"--hud"];
    if ((!probe && ![arguments[1] isEqual:@"--generated-interactive"]) ||
        arguments.count != 2u + audio + hud) return 2;
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    [NSApp finishLaunching];
    if (!NSScreen.mainScreen || !MTLCreateSystemDefaultDevice())
        return report(@{@"source":@"generated", @"executed":@NO, @"status":@"skip",
                        @"reason":@"no_display_or_device"}, 77);
    signal(SIGINT, SIG_IGN);
    return [[PS5Interactive new] runProbe:probe audio:audio hud:hud stress:stress];
}
