#import "Interactive.h"
#import <AppKit/AppKit.h>
#import "Hud.h"
#import "macos/controller.h"
#import "macos/metal_stream.h"
#import <QuartzCore/QuartzCore.h>

#include "FrameProducer.hpp"
#include "Scene.hpp"
#include "gpu/metal/executor.hpp"
#include "Tone.hpp"

#include <csignal>
#include <cstdio>
#include <string_view>

using namespace ps5::macos;
using ps5::gpu::metal::Admission;
using ps5::gpu::metal::Executor;
using ps5::gpu::metal::Ticket;

namespace {
FrameId frameId(Ticket ticket) {
    return {ticket.session, ticket.sequence, ticket.generation, unsigned(ticket.slot)};
}

// A completion can outlive both worker and session. Retire on the serial
// producer queue, including when AppKit discards a stale or failed delivery.
struct Lease {
    using Retired = void (^)(bool success, bool stale);
    std::shared_ptr<Executor> owner;
    Ticket ticket;
    id<MTLTexture> texture;
    double seconds;
    dispatch_queue_t queue;
    Retired retired;

    Lease(std::shared_ptr<Executor> executor, Ticket key, id<MTLTexture> image, double duration,
          dispatch_queue_t producer, Retired callback)
        : owner(std::move(executor)), ticket(key), texture(image), seconds(duration),
          queue(producer), retired(callback) {}
    Lease(const Lease&) = delete;
    ~Lease() { release(); }

    void release(bool stale = false) {
        if (!owner) return;
        auto executor = std::move(owner);
        auto key = ticket;
        auto done = retired;
        texture = nil;
        dispatch_async(queue, ^{
            auto success = executor->retire(key);
            if (!success || stale) dispatch_async(dispatch_get_main_queue(), ^{
                done(success, stale);
            });
        });
    }
};
}
#include "InteractiveStress.hpp"

namespace {
// The main thread tracks presentation order by sequence. Executor owns
// allocation, so a pending entry's array index need not match its GPU slot.
enum class Phase { free, encoding, ready, presenting };

struct Slot {
    std::shared_ptr<Lease> lease;
    Ticket ticket{};
    SceneState state;
    Phase phase{};
};

struct Session {
    MetalStream stream{320, 180, MetalStream::Source::generated};
    const uint64_t id = stream.session();
    Scene scene{stream.window().keyboard()};
    Hud hud{stream};
    std::unique_ptr<Tone> tone;
    std::array<Slot, 2> slots;
    std::shared_ptr<Executor> executor = std::make_shared<Executor>(stream.device(), id, slots.size());
    dispatch_queue_t producer;
    FrameProducer frames;
    uint64_t completed{}, nextDisplay{1};
    bool paused{}, pressing{}, moved{}, action{}, released{};

    Session(bool audio, dispatch_queue_t queue) : producer(queue) {
        if (audio) tone = std::make_unique<Tone>();
    }

    ~Session() {
        frames.cancel();
        if (tone) tone->stop();
        // stop() invalidates queued receipts. A copy may still be in flight
        // on the display queue, so abandon those textures without recycling.
        // Unsubmitted leases can retire normally. Executor::stop takes an
        // encoding mutex and must stay off the AppKit thread.
        stream.stop();
        for (auto& slot : slots)
            if (slot.phase == Phase::presenting) slot.lease->owner.reset();
        auto closing = std::move(executor);
        dispatch_async(producer, ^{ closing->stop(); });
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
    if (_session) _session->frames.cancel();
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

- (void)completed:(std::shared_ptr<Lease>)lease error:(NSString *)error {
    auto key = lease->ticket;
    if (_reason || !_session || _session->id != key.session) {
        lease->release(true);
        return;
    }
    auto& slot = _session->slotFor(key.sequence);
    if (slot.ticket != key || slot.phase != Phase::encoding)
        return [self finish:@"wrong_render_ticket" code:1];
    if (error || !lease->texture) return [self finish:error ?: @"missing_texture" code:1];
    ++_session->completed;
    slot.phase = Phase::ready;
    slot.lease = lease;
    _session->hud.completed(lease->seconds);
    if (_stress) _stress->retired[_restarts].texture = lease->texture;
}

// Called only after an accepted reservation. Compare a real delayed
// completion with the next session's actual ticket before releasing it.
- (void)accepted:(Ticket)key {
    if (_reason || !_session || key.session != _session->id) return;
    auto& s = *_session;
    auto& slot = s.slotFor(key.sequence);
    if (slot.phase != Phase::encoding || slot.ticket.sequence != key.sequence ||
        key.slot >= s.slots.size() || !key.generation || !s.frames.accepted(key.sequence))
        return [self finish:@"invalid_reservation" code:1];
    slot.ticket = key;
    if (!_stress || key.sequence != 1) return;
    if (_restarts) {
        auto& test = *_stress;
        if (!test.delayed) return [self finish:@"missing_delayed_ticket" code:1];
        auto old = test.delayed->ticket;
        if (old.session == key.session || key.sequence != old.sequence ||
            key.slot != old.slot || key.generation != old.generation)
            return [self finish:@"wrong_collision" code:1];
        test.retired[_restarts - 1].texture = test.delayed->texture;
        [self completed:test.delayed error:nil];
        test.delayed.reset();
        if (s.completed || slot.lease || slot.phase != Phase::encoding || s.stream.stats().presented)
            return [self finish:@"stale_completion" code:1];
        ++test.rejected;
    }
    if (_restarts < Stress::cycles) [self restart:nil];
}

- (void)hold:(std::shared_ptr<Lease>)lease error:(NSString *)error {
    if (_reason) return;
    if (!lease->texture || error || _stress->delayed)
        return [self finish:error ?: @"missing_delayed_texture" code:1];
    _stress->delayed = lease;
}

- (void)encode:(uint64_t)sequence state:(SceneState)state {
    bool delay = _stress && _restarts < Stress::cycles;
    auto producer = _producer;
    auto session = _session->id;
    auto executor = _session->executor;
    auto job = _session->frames.enqueue();
    __weak PS5Interactive *worker = self;
    auto retired = ^(bool success, bool stale) {
        auto owner = worker;
        if (!owner || owner->_reason) return;
        // The final window close may also discard in-flight work. Count
        // only the deliberately delayed collisions in the stress result.
        if (delay && stale && success) ++owner->_stress->staleRetired;
        if (!success && (owner->_stress || (owner->_session && owner->_session->id == session)))
            [owner finish:@"retire_failed" code:1];
    };
    dispatch_async(producer, ^{
        @autoreleasepool {
            auto fail = ^(NSString *reason) {
                dispatch_async(dispatch_get_main_queue(), ^{
                    auto owner = worker;
                    if (owner && owner->_session && owner->_session->id == session)
                        [owner finish:reason code:1];
                });
            };
            try {
                auto completion = ^(Ticket ticket, id<MTLTexture> texture, double seconds, NSError *error) {
                    auto lease = std::make_shared<Lease>(executor, ticket, texture, seconds, producer, retired);
                    // Metal may complete before submit returns. Bounce
                    // through this serial queue so accepted: is always
                    // enqueued first, even for an immediate callback.
                    dispatch_async(producer, ^{
                        dispatch_async(dispatch_get_main_queue(), ^{
                            NSString *reason = error ? @"render_failed" : nil;
                            if (delay) [worker hold:lease error:reason];
                            else [worker completed:lease error:reason];
                        });
                    });
                };
                auto reservation = job.run([&] { return Scene::batch(state); },
                    [&](const auto& batch) { return executor->submit(sequence, batch, completion); });
                if (!reservation) return;
                if (reservation->status != Admission::accepted)
                    return fail(@"executor_admission_failed");
                dispatch_async(dispatch_get_main_queue(), ^{ [worker accepted:reservation->ticket]; });
            } catch (const ps5::gpu::Error& error) {
                fail(@(error.reason));
            } catch (const std::exception& error) {
                fail(@(error.what()));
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
    auto sequence = s.frames.queued + 1;
    auto& slot = s.slotFor(sequence);
    if (slot.phase != Phase::free) return;
    if (_probe && !_stress) [self script:sequence];
    slot.state = s.scene.step(uint64_t(CACurrentMediaTime() * 1e6));
    if (s.tone && slot.state.action && !s.pressing) s.tone->trigger();
    s.pressing = slot.state.action;
    slot.ticket = {s.id, sequence}; // Slot and generation arrive from Executor.
    slot.phase = Phase::encoding;
    [self encode:sequence state:slot.state];
}

- (void)retire:(Receipt)receipt {
    auto& s = *_session;
    auto key = receipt.id;
    auto& slot = s.slotFor(key.sequence);
    if (frameId(slot.ticket) != key || slot.phase != Phase::presenting)
        return [self finish:@"wrong_receipt" code:1];
    if (receipt.error) {
        std::string_view reason(receipt.error);
        if (reason != "drawable_dropped" && reason != "drawable_unavailable")
            [self finish:@(receipt.error) code:1];
    } else {
        if (slot.state.input_us) s.hud.presented(slot.state.input_us, receipt.presented);
        if (slot.state.x > 160) s.moved = true;
        if (s.moved && slot.state.action) s.action = true;
        if (s.action && !slot.state.action) s.released = true;
    }
    // Queue retirement before the next encode can claim this capacity.
    slot.lease->release();
    slot.lease.reset();
    slot.phase = Phase::free;
}

// A pause spans display ticks. Exercise the actual pause and resume
// actions, then submit sequence one in the same slot on every restart.
- (void)stressTick {
    auto& s = *_session;
    auto& test = *_stress;
    if (s.frames.queued || (_restarts && !test.delayed)) return;
    auto keys = s.stream.window().keyboard();
    if (!s.paused) {
        auto& old = test.retired[_restarts];
        // Unused weak references must never count as released sessions.
        if (test.released() > _restarts) return [self finish:@"untracked_release" code:1];
        old.tracked = true;
        old.keyboard = keys;
        old.executor = s.executor;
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
}

- (void)stressClose {
    auto& test = *_stress;
    test.finalStats = _session->stream.stats();
    test.session = _session->id;
    test.queued = _session->frames.queued;
    test.submitted = _session->frames.submitted;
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
        if (owner->_stress->released() == Stress::cycles + 1 &&
            owner->_stress->staleRetired == Stress::cycles) {
            [timer invalidate];
            [owner finish:@"stress_complete" code:0];
        }
    }];
}

- (void)tick {
    if (!_session || _reason) return;
    auto& s = *_session;
    try {
        if (_stress && (_restarts < Stress::cycles || !s.frames.queued))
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
        if (next.phase == Phase::ready && next.ticket.sequence == s.nextDisplay) {
            const auto key = frameId(next.lease->ticket);
            if (!s.stream.submit(key, next.lease->texture)) return [self finish:@"submit_failed" code:1];
            s.stream.complete(key);
            s.stream.flip(key);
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
        _session = std::make_unique<Session>(_audio, _producer);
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
        @"queued": @(s ? s->frames.queued : 0), @"submitted": @(s ? s->frames.submitted : 0),
        @"completed": @(s ? s->completed : 0),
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
            fields[@"queued"] = @(_stress->queued);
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
    // A regular activation can leave the probe behind a fullscreen Space.
    [NSApp setActivationPolicy:probe ? NSApplicationActivationPolicyAccessory
                                     : NSApplicationActivationPolicyRegular];
    [NSApp finishLaunching];
    if (!NSScreen.mainScreen || !MTLCreateSystemDefaultDevice())
        return report(@{@"source":@"generated", @"executed":@NO, @"status":@"skip",
                        @"reason":@"no_display_or_device"}, 77);
    signal(SIGINT, SIG_IGN);
    return [[PS5Interactive new] runProbe:probe audio:audio hud:hud stress:stress];
}
