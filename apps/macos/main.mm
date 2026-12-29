#import "Runner.h"
#import "SourceSession.h"
#import "RuntimeDisplay.h"
#import "macos/controller.h"
#include "macos/pacing.hpp"
#import "Interactive.h"
#include "StartupModes.hpp"
#import "macos/viewport.h"
#import "macos/guest_input.h"
#include "Replay.hpp"
#include "readback.hpp"
#include "samples.hpp"

#include <cmath>
#include "runtime/selected_executable.hpp"
#import "GeneratedReport.h"

// CI distributions keep the signed app and its writable worker tree together.
static NSString *workerPath(NSString *configured) {
#ifdef PS5_PACKAGED_UI
    NSString *root = NSBundle.mainBundle.bundlePath.stringByDeletingLastPathComponent;
    return [[root stringByAppendingPathComponent:@"runner"] stringByAppendingPathComponent:configured.lastPathComponent];
#else
    return configured;
#endif
}

static NSString *draw(NSInteger index, DisplayFrame& frame) try {
    int rc;
#ifdef LIVE_RUNNER
    if (index >= 2) rc = generated_frame(workerPath(@DRAW_DIRECTORY).fileSystemRepresentation, index == 2 ? 'A' : 'B', frame);
    else
#endif
    rc = synthetic_frame(index == 1, frame);
    if (rc == 77) return @"no_metal_device";
    return rc ? @"draw_validation_failed" : nil;
} catch (const ps5::gpu::Error& e) {
    return [NSString stringWithFormat:@"%s at word %zu", e.reason, e.offset];
} catch (const std::exception& e) {
    return @(e.what());
}

// One renderer per opened file. Rendering stays on the replay worker queue.
struct ReplaySession {
    ps5::ui::Replay data;
    MetalRenderer renderer;
};

static uint64_t appStartNS;

@interface LiveApp : NSObject <NSApplicationDelegate, NSWindowDelegate>
@end

@implementation LiveApp {
    NSWindow *_window;
    PS5Viewport *_viewport;
    PS5GuestInputView *_input;
    NSTextField *_path, *_status, *_caption, *_scope;
    NSTextView *_details;
    NSButton *_open, *_inspect, *_check, *_prepare, *_launch, *_pause, *_stop, *_draw;
    NSPopUpButton *_mode, *_sample;
    PS5Runner *_runner;
    BOOL _runtimeProbe;
    PS5RuntimeDisplay *_display;
    NSDictionary *_metrics;
    NSString *_displayError;
    NSSize _textureSize;
    uint64_t _priorSession;
    RuntimeResources _resources;
    PS5ControllerInput *_testController;
    GCController *_testDevice;
    NSDictionary *_probeResult;
    unsigned _releaseAttempts;
    __weak PS5RuntimeDisplay *_previousDisplay;
    std::weak_ptr<ps5::macos::RuntimeChannel> _previousChannel;
    PS5SourceSession *_source;
    BOOL _busy, _quitting, _smokeInteractive;
    NSMenuItem *_startScene, *_sceneAudio;
    NSObject *_activeSample;
    unsigned _submitted, _presented;
    NSButton *_openCapture, *_previous, *_next;
    NSSlider *_position;
    NSURL *_captureURL, *_smokeCapture, *_smokeImage;
    dispatch_queue_t _replayWorker;
    std::shared_ptr<ReplaySession> _replay;
    NSInteger _frameIndex;
    unsigned _smokeStep;
    presentation::Clock::time_point _visibilityDeadline;
}

#include "RuntimeProbe.inc"

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    _runner = [PS5Runner new];
    _source = [PS5SourceSession new];
    NSMenu *menu = [NSMenu new];
    NSMenu *app = [NSMenu new];
    [menu addItemWithTitle:@"" action:NULL keyEquivalent:@""].submenu = app;
    [app addItemWithTitle:@"Show Window" action:@selector(showWindow:) keyEquivalent:@"1"].target = self;
    [app addItemWithTitle:@"Quit PS5 Live" action:@selector(terminate:) keyEquivalent:@"q"];
    NSMenu *diagnosticMenu = [[NSMenu alloc] initWithTitle:@"Diagnostics"];
    diagnosticMenu.autoenablesItems = NO;
    [menu addItemWithTitle:@"Diagnostics" action:NULL keyEquivalent:@""].submenu = diagnosticMenu;
    _startScene = [diagnosticMenu addItemWithTitle:@"Start Interactive Scene"
        action:@selector(startScene:) keyEquivalent:@""];
    _sceneAudio = [diagnosticMenu addItemWithTitle:@"Generated Action Sound"
        action:@selector(toggleSceneAudio:) keyEquivalent:@""];
    _startScene.target = _sceneAudio.target = self;
    NSApp.mainMenu = menu;

#ifdef RUNTIME_FIXTURE
    _runtimeProbe = [NSProcessInfo.processInfo.arguments containsObject:@"--smoke-runtime"];
#endif
    auto style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable;
    NSWindow *host = _runtimeProbe ? [NSPanel alloc] : [NSWindow alloc];
    _window = [host initWithContentRect:NSMakeRect(0, 0, 980, 618)
        styleMask:style | (_runtimeProbe ? NSWindowStyleMaskNonactivatingPanel :
            NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable)
        backing:NSBackingStoreBuffered defer:NO];
    if (_runtimeProbe) _window.hidesOnDeactivate = NO;
    _window.title = @"PS5 Live";
    _window.releasedWhenClosed = NO;
    _window.contentMinSize = NSMakeSize(820, 560);
    _window.delegate = self;
    NSView *root = _window.contentView;
    auto button = [&](NSString *title, SEL action) {
        return [NSButton buttonWithTitle:title target:self action:action];
    };
    auto heading = [](NSString *text) {
        auto label = [NSTextField labelWithString:text];
        label.font = [NSFont systemFontOfSize:14 weight:NSFontWeightSemibold];
        return label;
    };
    auto row = [](NSArray *items) { return [NSStackView stackViewWithViews:items]; };
    _open = button(@"Open…", @selector(open:));
    _path = [NSTextField labelWithString:@"Choose an image or folder"];
    _path.lineBreakMode = NSLineBreakByTruncatingMiddle;
    [_path.widthAnchor constraintEqualToConstant:225].active = YES;
    _inspect = button(@"Inspect", @selector(run:));
    _check = button(@"Check", @selector(run:));
    _prepare = button(@"Prepare", @selector(run:));
    _launch = button(@"Launch", @selector(run:));
    _mode = [NSPopUpButton new];
    _scope = [NSTextField wrappingLabelWithString:@""];
    _scope.textColor = NSColor.secondaryLabelColor;
    [_scope.widthAnchor constraintEqualToConstant:322].active = YES;
#ifdef LIVE_RUNNER
    for (const auto& mode : startupModes) [_mode addItemWithTitle:@(mode.title)];
    _mode.target = self;
    _mode.action = @selector(modeChanged:);
    [self modeChanged:nil];
#else
    [_mode addItemWithTitle:@"Live startup unavailable"];
    _scope.stringValue = @"Requires CPU support and tests.";
#endif
    _pause = button(@"Pause", @selector(togglePause:));
    _pause.toolTip = @"Suspend the launch worker. Wall-clock deadlines continue while paused.";
    _stop = button(@"Stop", @selector(stop:));
    _status = heading(@"Ready");
    [_status.widthAnchor constraintLessThanOrEqualToConstant:322].active = YES;
    _status.lineBreakMode = NSLineBreakByTruncatingTail;
    _sample = [NSPopUpButton new];
    [_sample addItemsWithTitles:@[@"Synthetic · 1.0", @"Synthetic · 0.5"]];
#ifdef LIVE_RUNNER
    [_sample addItemsWithTitles:@[@"Generated A", @"Generated B"]];
#endif
    _draw = button(@"Draw", @selector(drawSample:));
    NSScrollView *scroll = [NSTextView scrollableTextView];
    _details = (NSTextView *)scroll.documentView;
    _details.editable = NO;
    _details.font = [NSFont monospacedSystemFontOfSize:12 weight:NSFontWeightRegular];
    _details.textContainerInset = NSMakeSize(8, 8);
    _details.string = @"Inspect and Check are read-only. Launch runs CPU qualification before a bounded guest start.";
#ifndef LIVE_RUNNER
    _details.string = @"Live launch and generated draws require a CPU build with tests enabled.";
#endif
    NSStackView *panel = [NSStackView stackViewWithViews:@[
        heading(@"Local source"), row(@[_open, _path]), row(@[_inspect, _check, _prepare]),
        heading(@"Bounded startup"), _mode, _scope, row(@[_launch, _pause, _stop]), _status, scroll,
        heading(@"Metal samples"), row(@[_sample, _draw])]];
    panel.orientation = NSUserInterfaceLayoutOrientationVertical;
    panel.alignment = NSLayoutAttributeLeading;
    panel.spacing = 10;
    panel.translatesAutoresizingMaskIntoConstraints = NO;
    [root addSubview:panel];
    [NSLayoutConstraint activateConstraints:@[
        [panel.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:20],
        [panel.topAnchor constraintEqualToAnchor:root.topAnchor constant:20],
        [panel.bottomAnchor constraintEqualToAnchor:root.bottomAnchor constant:-20],
        [panel.widthAnchor constraintEqualToConstant:322],
        [scroll.widthAnchor constraintEqualToAnchor:panel.widthAnchor],
        [_status.widthAnchor constraintEqualToAnchor:panel.widthAnchor]]];

    _viewport = [[PS5Viewport alloc] initWithFrame:NSZeroRect device:MTLCreateSystemDefaultDevice()];
    [root addSubview:_viewport];
    _input = [[PS5GuestInputView alloc] initWithFrame:NSZeroRect];
    _input.hidden = YES;
    [root addSubview:_input];
    _caption = [NSTextField labelWithString:_viewport.device ? @"No frame submitted" : @"Metal unavailable"];
    _caption.alignment = NSTextAlignmentCenter;
    _caption.maximumNumberOfLines = 2;
    _caption.font = [NSFont systemFontOfSize:12];
    [root addSubview:_caption];
    _replayWorker = dispatch_queue_create("ps5.offline-replay", DISPATCH_QUEUE_SERIAL);
    _openCapture = button(@"Open Capture…", @selector(openCapture:));
    _openCapture.toolTip = @"Replay a PS5G or PS5S capture offline";
    _previous = button(@"Previous", @selector(navigate:));
    _next = button(@"Next", @selector(navigate:));
    _position = [NSSlider sliderWithValue:0 minValue:0 maxValue:1 target:self action:@selector(navigate:)];
    _position.continuous = NO;
    _position.accessibilityLabel = @"Replay frame";
    NSStackView *controls = row(@[_openCapture, _previous, _position, _next]);
    controls.translatesAutoresizingMaskIntoConstraints = NO;
    [root addSubview:controls];
    [NSLayoutConstraint activateConstraints:@[
        [controls.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:360],
        [controls.trailingAnchor constraintEqualToAnchor:root.trailingAnchor constant:-20],
        [controls.bottomAnchor constraintEqualToAnchor:root.bottomAnchor constant:-14],
        [_position.widthAnchor constraintGreaterThanOrEqualToConstant:80]]];
    [self windowDidResize:notification];
    [self setBusy:NO];
    NSArray *args = NSProcessInfo.processInfo.arguments;
    _smokeInteractive = [args containsObject:@"--smoke-interactive"];
    if (_smokeInteractive && args.count != 2) exit(2);
    NSUInteger flag = [args indexOfObject:@"--smoke-replay"];
    if (flag != NSNotFound) {
        if (flag + 1 >= args.count) exit(2);
        _smokeCapture = [NSURL fileURLWithPath:args[flag + 1]];
    }
    if ([args containsObject:@"--smoke-launch"]) {
        if (args.count != 3 || ![args[1] isEqual:@"--smoke-launch"]) exit(2);
        // This private diagnostic asserts the staged worker's boundary report.
        [_mode selectItemWithTitle:@"Staged launch diagnostic"];
        [self modeChanged:nil];
        if (![_launch.toolTip isEqual:@"--execute-launch"]) exit(2);
        _smokeImage = [NSURL fileURLWithPath:args[2]];
    }
#ifdef RUNTIME_FIXTURE
    if (_runtimeProbe && args.count != 2) exit(2);
#endif
    BOOL smoke = _runtimeProbe || _smokeCapture || _smokeImage || [args containsObject:@"--smoke"];
    if (smoke) {
        if (!_viewport.device || !NSScreen.mainScreen) {
            fprintf(stderr, "no_display_or_device\n");
            exit(77);
        }
        // Keep the display test visible when launched from another Space.
        _window.level = NSFloatingWindowLevel;
        _window.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                     NSWindowCollectionBehaviorFullScreenAuxiliary;
    }
    if (_runtimeProbe) {
        // Keep this unattended probe small and leave the user's app active.
        _window.title = @"Generated runtime display check";
        _window.contentMinSize = NSMakeSize(320, 180);
        [panel setHidden:YES];
        controls.hidden = _caption.hidden = YES;
        [_window setContentSize:NSMakeSize(320, 180)];
        [_window setFrameTopLeftPoint:NSMakePoint(NSMinX(NSScreen.mainScreen.visibleFrame),
                                                   NSMaxY(NSScreen.mainScreen.visibleFrame))];
        [self layoutViewport];
        [_window orderFrontRegardless];
    } else {
        [_window center];
        [self showWindow:nil];
        [NSApp activate];
    }
    if (appStartNS)
        fprintf(stderr, "ARM_APP main_to_ready_ms=%.3f\n", (staticLaunchTimeNS() - appStartNS) / 1e6);
    if (_smokeInteractive) {
        if (!_viewport.device || !NSScreen.mainScreen) exit(77);
        dispatch_async(dispatch_get_main_queue(), ^{ [self smokeInteractive]; });
    } else if (smoke) {
        _visibilityDeadline = presentation::Clock::now() + std::chrono::seconds(5);
        [self waitForDisplay];
    }
}

- (void)waitForDisplay {
    if (_window.occlusionState & NSWindowOcclusionStateVisible) {
        [self performSelector:@selector(smoke) withObject:nil afterDelay:0.3];
    } else if (presentation::Clock::now() < _visibilityDeadline) {
        [_window orderFrontRegardless];
        [self performSelector:@selector(waitForDisplay) withObject:nil afterDelay:0.1];
    } else {
        fprintf(stderr, "smoke_window_occluded\n");
        exit(1);
    }
}

// Drive the real controls with a generated three-frame M capture.
- (void)smokeReplay {
    if (!_busy) {
        if (!_smokeStep) {
            [_window setContentSize:NSMakeSize(820, 560)];
            [self replayFrame:0 opening:_smokeCapture];
            [_window close];
            [self showWindow:nil];
            if (_busy || !_viewport.hidden || _replay) exit(1);
            [self replayFrame:0 opening:_smokeCapture];
        } else if (_smokeStep == 6) {
            if (!_replay || _frameIndex || _viewport.hidden || !_next.enabled ||
                ![_details.string containsString:@"capture_not_regular"]) {
                fprintf(stderr, "failed_open_changed_frame\n");
                exit(1);
            }
            exit(0);
        } else {
            constexpr NSInteger expected[]{0, 1, 2, 1, 0};
            NSInteger index = expected[_smokeStep - 1];
            if (!_replay || _replay->data.frames.size() != 3 || _frameIndex != index ||
                _previous.enabled != (index > 0) || _next.enabled != (index < 2) ||
                _position.integerValue != index || _viewport.hidden ||
                ![_status.stringValue isEqualToString:@"Offline replay displayed"] ||
                ![_details.string containsString:@"Recorded events"]) {
                fprintf(stderr, "replay_smoke_failed %s\n", _details.string.UTF8String);
                exit(1);
            }
            printf("%s\n", _caption.stringValue.UTF8String);
            if (_smokeStep == 5) {
                // A failed replacement must preserve the last confirmed frame.
                [self replayFrame:0 opening:_smokeCapture.URLByDeletingLastPathComponent];
            } else if (_smokeStep == 4) {
                _position.integerValue = 0;
                [_position sendAction:_position.action to:self];
            } else {
                [(_smokeStep == 3 ? _previous : _next) performClick:nil];
            }
        }
        ++_smokeStep;
    }
    [self performSelector:@selector(smokeReplay) withObject:nil afterDelay:0.2];
}

// Explicit private test. Cancel before guest dispatch, then restart only after the
// first worker has acknowledged cancellation and released its runner slot.
- (void)smokeLaunchCompleted:(NSDictionary *)report error:(NSString *)error stopped:(BOOL)stopped {
    if (!_window.visible || _quitting || ![_launch.toolTip isEqual:@"--execute-launch"]) exit(1);
    if (_source.cold) {
        if (_launch.enabled != _source.canLaunch || _stop.enabled != (_source.url != nil)) exit(1);
    } else if (!_launch.enabled || _stop.enabled) exit(1);
    if (_smokeStep == 0 || (_smokeStep == 3 && _source.cold)) {
        if (stopped || error || ![report[@"status"] isEqual:@"pass"] || ![report[@"executed"] isEqual:@NO]) exit(1);
        ++_smokeStep;
        [_launch performClick:nil];
        if (!_stop.enabled || _launch.enabled) exit(1);
        if (_smokeStep == 4) return;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 400 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
            if (self->_stop.enabled) {
                ++self->_smokeStep;
                [self->_stop performClick:nil];
            }
        });
    } else if (_smokeStep <= 2) {
        if (_smokeStep != 2 || !stopped || ![report[@"reason"] isEqual:@"cancelled"] || ![report[@"executed"] isEqual:@NO]) {
            fprintf(stderr, "cancellation_failed %s\n", _details.string.UTF8String);
            exit(1);
        }
        fprintf(stderr, "pre_dispatch_cancelled_restarting\n");
        ++_smokeStep;
        if (_source.cold) {
            if (_source.url || _stop.enabled || _launch.enabled) exit(1);
            return [self selectSource:_smokeImage];
        }
        [_launch performClick:nil];
        if (!_stop.enabled || _launch.enabled) exit(1);
    } else {
        if (!report) exit(1);
        NSData *json = [NSJSONSerialization dataWithJSONObject:report options:0 error:nil];
        if (!json || fwrite(json.bytes, 1, json.length, stdout) != json.length) exit(1);
        putchar('\n');
        if (expectedLaunchStop(report, error, stopped)) {
            fprintf(stderr, "restart_reached_diagnostic_stop\n");
            exit(0);
        }
        exit(!stopped && !error && [report[@"executed"] isEqual:@YES] &&
             [report[@"source_unchanged"] isEqual:@YES] && [report[@"verified"] isEqual:@YES] ? 0 : 1);
    }
}

// Explicit display test. Exercise the same controls as a user without opening a source.
- (void)smoke {
    if (_runtimeProbe) return [self run:_launch];
    if (_smokeImage) return [self selectSource:_smokeImage];
    if (_smokeCapture) return [self smokeReplay];
    if (!_busy) {
        if (_draw.hiddenOrHasHiddenAncestor || _details.visibleRect.size.height < 40) {
            fprintf(stderr, "controls_not_visible\n");
            exit(1);
        }
        if (_submitted != _presented) {
            fprintf(stderr, "%s\n", _status.stringValue.UTF8String);
            exit(1);
        }
        if (_presented) printf("%s\n", _caption.stringValue.UTF8String);
        if (_presented == _sample.numberOfItems + 1) exit(0);
        if (_presented == 1) [_window setContentSize:NSMakeSize(840, 560)];
        if (_presented == 2) {
            // Close before the readback can return to the main queue.
            [self drawSample:nil];
            [_window close];
            [self showWindow:nil];
            if (_busy || !_viewport.hidden || _presented != 2) {
                fprintf(stderr, "sample_survived_close\n");
                exit(1);
            }
        }
        [_sample selectItemAtIndex:_presented % _sample.numberOfItems];
        [_draw performClick:nil];
    }
    [self performSelector:@selector(smoke) withObject:nil afterDelay:0.3];
}

- (void)windowDidResize:(NSNotification *)notification { [self layoutViewport]; }

- (void)layoutViewport {
    NSSize size = _window.contentView.bounds.size;
    if (_runtimeProbe) {
        _viewport.frame = _input.frame = _window.contentView.bounds;
        return;
    }
    CGFloat width = size.width - 380;
    auto source = _textureSize.width ? _textureSize : NSMakeSize(1, 1);
    auto frame = ps5::macos::fit(width, size.height - 100, _window.backingScaleFactor,
                                  source.width, source.height);
    _viewport.frame = NSMakeRect(360 + frame.x, 80 + frame.y, frame.width, frame.height);
    _input.frame = _viewport.frame;
    _caption.frame = NSMakeRect(350, 43, width + 20, 35);
}

- (void)windowDidChangeBackingProperties:(NSNotification *)notification {
    [self windowDidResize:notification];
}

- (void)showWindow:(id)sender {
    [_window makeKeyAndOrderFront:nil];
}

- (BOOL)applicationShouldHandleReopen:(NSApplication *)app hasVisibleWindows:(BOOL)visible {
    [self showWindow:nil];
    return YES;
}

- (void)setBusy:(BOOL)busy {
    _busy = busy;
    _startScene.enabled = _sceneAudio.enabled = !busy && !_quitting;
    _open.enabled = !busy;
    _openCapture.enabled = !busy && _viewport.device;
    NSInteger count = _replay ? _replay->data.frames.size() : 0;
    _previous.enabled = !busy && count && _frameIndex > 0;
    _next.enabled = !busy && _frameIndex + 1 < count;
    _position.enabled = !busy && count > 1;
    _position.maxValue = MAX(1, count - 1);
    _position.integerValue = count ? _frameIndex : 0;
    _inspect.enabled = _check.enabled = !busy && _source.url;
    _draw.enabled = _sample.enabled = !busy && _viewport.device;
#ifdef LIVE_RUNNER
    _prepare.enabled = _launch.enabled = !busy && _source.canLaunch;
    _mode.enabled = _launch.enabled && !_source.url.hasDirectoryPath && !ps5::runtime::static_selection_enabled();
#else
    _prepare.enabled = _launch.enabled = _mode.enabled = NO;
#endif
    _pause.enabled = NO;
    _pause.title = @"Pause";
    BOOL canReturn = !busy && _source.cold && _source.url;
    _stop.title = canReturn ? @"Return to Picker" : @"Stop";
    _stop.enabled = busy || canReturn;
    if (!busy && _quitting) [NSApp replyToApplicationShouldTerminate:YES];
}

- (void)toggleSceneAudio:(NSMenuItem *)sender {
    if (!_busy) sender.state = sender.state == NSControlStateValueOn ? NSControlStateValueOff : NSControlStateValueOn;
}

- (void)startScene:(id)sender {
    if (_busy || _quitting || _window.attachedSheet) return;
    if (!_window.visible) [self showWindow:nil];

    // No image path, capture, Pad transport or guest startup mode crosses
    // into this child. Its own window owns input and display callbacks.
    BOOL probe = _smokeInteractive && _smokeStep == 1;
    NSArray *args = probe ? @[@"--generated-probe"] :
        _sceneAudio.state == NSControlStateValueOn ? @[@"--generated-interactive", @"--audio"] :
                                                     @[@"--generated-interactive"];
    _replay.reset();
    _captureURL = nil;
    [self resetViewport];
    [self setBusy:YES];
    _caption.stringValue = @"Generated scene in a separate window";
    _status.stringValue = @"Running interactive diagnostic…";
    _details.string = @"Generated scene · No guest execution\n\n"
        @"Move with WASD, arrows, left stick or D-pad. Hold Space or a face button to change the marker.\n\n"
        @"In the scene window\n⌘P   Pause or resume\n⌘R   Restart\n⌘I   Toggle performance overlay\n⌘.   Stop\n⌘Q   Quit scene";
    [_runner run:NSBundle.mainBundle.executablePath arguments:args
       completion:^(NSDictionary *report, NSString *error, BOOL stopped) {
        BOOL generated = generatedReport(report);
        NSString *summary = error ?: @"invalid_generated_report";
        if (generated) {
            NSData *json = [NSJSONSerialization dataWithJSONObject:report
                options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys error:nil];
            summary = [[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding];
            if (error) summary = [NSString stringWithFormat:@"%@\n%@", error, summary];
        }
        self->_caption.stringValue = @"Generated diagnostic · No guest execution";
        self->_status.stringValue = generated && !error && [report[@"status"] isEqual:@"pass"] ?
            @"Generated scene finished" : stopped && !report ? @"Generated scene interrupted" :
            generated && [report[@"status"] isEqual:@"skip"] ? @"Generated scene unavailable" :
            @"Generated scene failed";
        self->_details.string = summary;
        [self->_details scrollRangeToVisible:NSMakeRange(0, 0)];
        [self setBusy:NO];
        if (self->_smokeInteractive && !self->_quitting)
            [self smokeInteractiveCompleted:report error:error stopped:stopped];
    }];
}

// Use the actual menu and Stop button. A second child starts only after
// PS5Runner has drained the first report and released its single worker slot.
- (void)smokeInteractive {
    if (!_startScene.enabled || !_sceneAudio.enabled || _source.url || _replay || _busy) exit(1);
    [_startScene.menu performActionForItemAtIndex:[_startScene.menu indexOfItem:_startScene]];
    if (!_busy || !_stop.enabled || _startScene.enabled || _sceneAudio.enabled || _pause.enabled) exit(1);
    if (_smokeStep) return;
    // Give slow launches extra time to bring the scene to the front.
    // Only a cooperative cancellation report can authorize the restart.
    _visibilityDeadline = presentation::Clock::now() + std::chrono::seconds(10);
    [self performSelector:@selector(smokeStopScene) withObject:nil afterDelay:2];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 45 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        fprintf(stderr, "interactive_smoke_timeout\n");
        self->_smokeStep = 2;
        [self stop:nil];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            exit(1);
        });
    });
}

- (void)smokeStopScene {
    if (_smokeStep || !_stop.enabled) return;
    if (NSApp.active && presentation::Clock::now() < _visibilityDeadline)
        [self performSelector:@selector(smokeStopScene) withObject:nil afterDelay:0.1];
    else [_stop performClick:nil];
}

- (void)smokeInteractiveCompleted:(NSDictionary *)report error:(NSString *)error stopped:(BOOL)stopped {
    if (_busy || !_startScene.enabled || !_sceneAudio.enabled || _stop.enabled) exit(1);
    if (generatedReport(report) && [report[@"status"] isEqual:@"skip"]) exit(77);
    if (_smokeStep == 0 && stopped && !error && generatedReport(report) &&
        [report[@"status"] isEqual:@"pass"] && [report[@"reason"] isEqual:@"cancelled"]) {
        fprintf(stderr, "generated_scene_cancelled_restarting\n");
        ++_smokeStep;
        [self smokeInteractive];
        return;
    }
    if (_smokeStep == 1 && !stopped && !error && generatedProbePassed(report)) {
        puts(_details.string.UTF8String);
        exit(0);
    }
    fprintf(stderr, "interactive_smoke_failed %s\n", _details.string.UTF8String);
    exit(1);
}

- (void)open:(id)sender {
    if (_busy || _quitting || _window.attachedSheet) return;
    NSOpenPanel *picker = NSOpenPanel.openPanel;
    picker.canChooseDirectories = YES;
    [picker beginSheetModalForWindow:_window completionHandler:^(NSModalResponse result) {
        if (result != NSModalResponseOK) return;
        [self selectSource:picker.URL];
    }];
}

- (void)selectSource:(NSURL *)url {
    if (_busy || _quitting || ![_source select:url]) return;
    _runner.selectionNS = staticLaunchTimeNS();
#ifdef LIVE_RUNNER
    if (url.hasDirectoryPath || ps5::runtime::static_selection_enabled()) {
        [_mode selectItemAtIndex:0];
        [self modeChanged:nil];
    }
#endif
    _path.stringValue = url.lastPathComponent;
    _path.toolTip = url.path;
    [self run:_inspect];
}

- (void)returnToPicker {
    [_source clear];
    _path.stringValue = @"Choose an image or folder";
    _path.toolTip = nil;
    _replay.reset();
    _captureURL = nil;
    _metrics = nil;
    _input.hidden = YES;
    [self resetViewport];
    _caption.stringValue = @"No frame submitted";
}

- (void)openCapture:(id)sender {
    if (_busy) return;
    NSOpenPanel *picker = NSOpenPanel.openPanel;
    picker.message = @"Choose a PS5G or PS5S capture for offline replay.";
    [picker beginSheetModalForWindow:_window completionHandler:^(NSModalResponse result) {
        if (result == NSModalResponseOK && picker.URL) [self replayFrame:0 opening:picker.URL];
    }];
}

- (void)navigate:(id)sender {
    if (!_replay || _busy) return;
    NSInteger index = sender == _position ? std::lround(_position.doubleValue) :
        _frameIndex + (sender == _next ? 1 : -1);
    if (index < 0 || index >= (NSInteger)_replay->data.frames.size()) return;
    [self replayFrame:index opening:nil];
}

- (void)replayFrame:(NSInteger)index opening:(NSURL *)url {
    if (_busy || (!url && !_replay)) return;
    if (_textureSize.width) [self resetViewport];
    [self setBusy:YES];
    _stop.enabled = NO;
    _status.stringValue = url ? @"Validating capture…" : @"Rendering replay…";
    NSObject *token = [NSObject new];
    _activeSample = token;
    NSURL *file = url ?: _captureURL;
    auto session = url ? std::make_shared<ReplaySession>() : _replay;
    dispatch_async(_replayWorker, ^{
        DisplayFrame frame{'R'};
        NSString *error = nil, *details = nil;
        try {
            if (url) session->data = ps5::ui::Replay::load(file.fileSystemRepresentation);
            const auto& selected = session->data.frames.at(index);
            frame.fence = selected.draw.fence;
            frame.gain = selected.shaders.gain;
            Readback clear;
            int rc = session->renderer.render(selected.draw, selected.shaders, clear, frame.rgba);
            if (rc) error = rc == 77 ? @"Metal unavailable" : @"Replay render failed";
            details = @(session->data.diagnostics(index).c_str());
        } catch (const ps5::gpu::Error& e) {
            NSMutableString *message = [NSMutableString stringWithFormat:@"Offline replay · %s\n%s offset %zu",
                e.reason, e.stage ?: "capture", e.offset];
            if (e.operation) [message appendFormat:@"   Word 0x%08x", *e.operation];
            if (e.word_address) [message appendFormat:@"\nWord address 0x%llx", (unsigned long long)*e.word_address];
            if (e.draw_index) [message appendFormat:@"\nQueue %u   Submission %zu   PC 0x%llx",
                e.queue_id, *e.draw_index + 1, (unsigned long long)e.submit_pc];
            if (e.bytes) [message appendFormat:@"\nRange 0x%llx   %zu bytes", (unsigned long long)e.address, e.bytes];
            error = message;
        } catch (const std::exception& e) {
            error = @(e.what());
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            if (self->_activeSample != token) return;
            void (^finish)(NSString *) = ^(NSString *failure) {
                if (self->_activeSample != token) return;
                self->_activeSample = nil;
                if (failure) {
                    self->_status.stringValue = @"Replay failed";
                    self->_details.string = [NSString stringWithFormat:@"%@\n%@", file.lastPathComponent, failure];
                } else {
                    // Commit navigation only after the viewport confirms this drawable.
                    self->_replay = session;
                    self->_frameIndex = index;
                    self->_captureURL = file;
                    self->_status.stringValue = @"Offline replay displayed";
                    self->_caption.stringValue = [NSString stringWithFormat:
                        @"Offline replay   ·   %ld of %zu   ·   Fence %u",
                        (long)index + 1, session->data.frames.size(), frame.fence];
                    self->_details.string = [NSString stringWithFormat:@"%@\n%@", file.lastPathComponent, details];
                }
                [self->_details scrollRangeToVisible:NSMakeRange(0, 0)];
                [self setBusy:NO];
            };
            if (error) return finish(error);
            self->_status.stringValue = @"Waiting for replay display…";
            [self->_viewport presentFrame:frame completion:finish];
        });
    });
}

- (void)modeChanged:(id)sender {
    NSInteger index = _mode.indexOfSelectedItem;
    if (index < 0 || index >= (NSInteger)startupModes.size()) return;
    const auto& mode = startupModes[index];
    _scope.stringValue = startupDescription(@(mode.launch));
    _prepare.toolTip = @(mode.prepare);
    _launch.toolTip = @(mode.launch);
}

- (void)resetViewport {
    [_viewport reset];
    _textureSize = NSZeroSize;
    [self layoutViewport];
}

- (void)runtimeCaption {
    _caption.stringValue = [NSString stringWithFormat:
        @"%@ · Session %@ · %@ presented · %.1f FPS\nCPU encode %.2f ms · GPU %.2f ms · p95 %.2f ms · Queue %@ (peak %@)",
        _runtimeProbe ? @"Generated" : @"Live", _metrics[@"session"], _metrics[@"presented"],
        [_metrics[@"fps"] doubleValue], [_metrics[@"cpu_ms"] doubleValue],
        [_metrics[@"gpu_ms"] doubleValue], [_metrics[@"p95_ms"] doubleValue],
        _metrics[@"depth"], _metrics[@"peak"]];
}

- (void)connectRuntime:(std::shared_ptr<ps5::macos::RuntimeChannel>)channel generation:(uint64_t)generation {
    _display = [[PS5RuntimeDisplay alloc] initWithViewport:_viewport channel:channel generated:_runtimeProbe
        resize:^(NSSize size) {
            if (![self->_source accepts:generation]) return;
            if (NSEqualSizes(self->_textureSize, size)) return;
            self->_textureSize = size;
            [self layoutViewport];
        } update:^(NSDictionary *metrics) {
            if (![self->_source accepts:generation]) return;
            self->_metrics = metrics;
            if (!self->_runner.paused) [self runtimeCaption];
            if (self->_runtimeProbe) [self probeFrame];
        } failure:^(NSString *reason) {
            if (![self->_source accepts:generation]) return;
            self->_displayError = reason;
            [self stop:nil];
        }];
    if (_runtimeProbe) [self probeConnected:channel];
}

- (void)showInput {
    _input.hidden = NO;
    [_window makeFirstResponder:_input];
    if (_metrics) return [self runtimeCaption];
    _caption.stringValue = @"No frame submitted · Click above for input · WASD, arrows, Space, Return";
}

- (void)run:(NSButton *)sender {
    if (_busy || (!_source.url && !(_runtimeProbe && sender == _launch))) return;
    if (sender == _launch) _runner.launchNS = staticLaunchTimeNS();
    NSString *worker = workerPath(@STATIC_RUNNER);
    NSString *operation = sender.title;
    NSArray *args;
    NSString *selected = nil;
#ifdef RUNTIME_FIXTURE
    if (_runtimeProbe) {
        worker = workerPath(@RUNTIME_FIXTURE);
        operation = @"Generated runtime probe";
        args = @[@"--generated"];
    } else
#endif
#ifdef LIVE_RUNNER
    if (sender == _launch || sender == _prepare) {
        worker = workerPath(@LIVE_RUNNER);
        NSInteger index = _mode.indexOfSelectedItem;
        if (index < 0 || index >= (NSInteger)startupModes.size()) return;
        const auto& mode = startupModes[index];
        operation = [NSString stringWithFormat:@"%@ · %@", sender.title, @(mode.title)];
        if (!_source.canLaunch || (_source.url.hasDirectoryPath && !mode.session_window)) return;
        selected = _source.executable;
        args = mode.arguments(_source.url.path, sender == _prepare);
    } else
#endif
    {
        args = @[sender == _check ? @"check" : @"inspect", _source.url.path, @"--json"];
    }
    const auto generation = [_source begin];
    if (!generation) return;
    _metrics = nil;
    _displayError = nil;
    _replay.reset();
    _captureURL = nil;
    [self resetViewport];
    _caption.stringValue = @"No frame submitted";
    [self setBusy:YES];
    _status.stringValue = _runtimeProbe ? @"Starting generated runtime probe…" :
        sender == _launch && ps5::runtime::static_selection_enabled() ? @"Preparing ARM code and starting guest…" :
        sender == _launch ? @"Qualifying CPU and starting guest…" :
        [sender.title stringByAppendingString:@"…"];
    NSString *invocation = [args componentsJoinedByString:@"\n"];
    _details.string = invocation;
    auto start = presentation::Clock::now();
    NSTimer *timer = [NSTimer scheduledTimerWithTimeInterval:1 repeats:YES block:^(NSTimer *) {
        if (![self->_source accepts:generation]) return;
        auto elapsed = std::chrono::duration<double>(presentation::Clock::now() - start);
        self->_details.string = [NSString stringWithFormat:@"%@\n\nWorker elapsed  %.0f s", invocation, elapsed.count()];
    }];
    std::shared_ptr<ps5::macos::GuestKeyboard> keyboard;
    void (^runtime)(std::shared_ptr<ps5::macos::RuntimeChannel>) = nil;
    if (sender == _launch && (_runtimeProbe || [args.lastObject isEqual:@"--execute-launch"])) {
        [self showInput];
        keyboard = _input.keyboard;
        runtime = ^(std::shared_ptr<ps5::macos::RuntimeChannel> channel) {
            [self connectRuntime:channel generation:generation];
        };
    }
    _pause.enabled = sender == _launch;
    [_runner run:worker arguments:args keyboard:keyboard runtime:runtime selected:selected
      completion:^(NSDictionary *report, NSString *error, BOOL stopRequested) {
        [timer invalidate];
        if (![self->_source owns:generation]) return;
        self->_pause.enabled = NO;
        self->_input.hidden = YES;
        auto finish = ^{
            NSString *status = [self->_source finish:generation inspection:sender == self->_inspect
                report:report error:self->_displayError ?: error stopped:stopRequested];
            if (!status) return;
            if (self->_runtimeProbe && self->_display)
                self->_resources = [self->_display resources];
            self->_display = nil;
            if (self->_viewport.hidden) [self resetViewport];
            if (self->_metrics && !self->_displayError) [self runtimeCaption];
            else self->_caption.stringValue = self->_displayError ?: @"No frame submitted";
            self->_details.string = [NSString stringWithFormat:@"%@\n\n%@", operation,
                diagnostics(report, error, stopRequested)];
            [self->_details scrollRangeToVisible:NSMakeRange(0, 0)];
            self->_status.stringValue = self->_displayError ?: status;
            if (self->_source.cold && !self->_source.url && !self->_runtimeProbe) [self returnToPicker];
            [self setBusy:NO];
            if (self->_runtimeProbe) [self runtimeDone:report error:error stopped:stopRequested];
            if (self->_smokeImage) [self smokeLaunchCompleted:report error:error stopped:stopRequested];
        };
        if (self->_display) [self->_display drain:finish];
        else finish();
    }];
}

- (void)togglePause:(id)sender {
    if (!_pause.enabled) return;
    BOOL resuming = _runner.paused;
    if (!(resuming ? [_runner resume] : [_runner pause])) {
        _status.stringValue = resuming ? @"Could not resume worker" : @"Could not pause worker";
        return;
    }
    _pause.title = resuming ? @"Pause" : @"Resume";
    _status.stringValue = resuming ? @"Launch worker running…" : @"Paused · Deadlines still apply";
    if (_display) {
        _display.paused = !resuming;
        if (resuming) [self showInput];
        else {
            _input.hidden = YES;
            _caption.stringValue = @"Paused · Input released";
        }
    }
}

- (void)stop:(id)sender {
    if (!_stop.enabled) return;
    if (!_busy) {
        [self returnToPicker];
        _details.string = @"";
        _status.stringValue = @"Ready";
        return [self setBusy:NO];
    }
    [_source stop];
    _stop.enabled = NO;
    _pause.enabled = NO;
    _input.hidden = YES;
    _caption.stringValue = @"No frame submitted";
    _status.stringValue = @"Stopping…";
    [_runner stop];
    [_display stop];
}

- (void)cancelDisplay {
    // Invalidate both the worker token and the pending viewport callback.
    // Neither can publish into a new session after the window reopens.
    _activeSample = nil;
    _replay.reset();
    _captureURL = nil;
    [self resetViewport];
    _caption.stringValue = @"No frame submitted";
    _status.stringValue = @"Display cancelled";
    _details.string = @"";
    [self setBusy:NO];
}

- (void)windowWillClose:(NSNotification *)notification {
    if (_activeSample) [self cancelDisplay];
    else [self stop:nil];
    if (_textureSize.width) [self resetViewport];
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)sender {
    if (_activeSample) [self cancelDisplay];
    if (!_busy) return NSTerminateNow;
    _quitting = YES;
    [self stop:nil];
    return NSTerminateLater;
}

- (void)drawSample:(id)sender {
    if (_busy) return;
    if (_textureSize.width) [self resetViewport];
    [self setBusy:YES];
    _stop.enabled = NO;
    NSInteger index = _sample.indexOfSelectedItem;
    NSString *name = _sample.titleOfSelectedItem;
    _status.stringValue = @"Validating readback…";
    _details.string = name;
    NSObject *token = [NSObject new];
    _activeSample = token;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        DisplayFrame frame{};
        NSString *error = draw(index, frame);
        dispatch_async(dispatch_get_main_queue(), ^{
            if (self->_activeSample != token) return;
            unsigned number = ++self->_submitted;
            if (error) {
                self->_activeSample = nil;
                self->_status.stringValue = error;
                [self setBusy:NO];
                return;
            }
            self->_status.stringValue = @"Waiting for presentation…";
            [self->_viewport presentFrame:frame completion:^(NSString *failure) {
                if (self->_activeSample != token) return;
                self->_activeSample = nil;
                if (!failure) {
                    self->_replay.reset();
                    self->_captureURL = nil;
                    ++self->_presented;
                    self->_caption.stringValue = [NSString stringWithFormat:@"%@   ·   Frame %u   ·   32 × 32", name, number];
                }
                self->_status.stringValue = failure ?: @"Presented";
                self->_details.string = [NSString stringWithFormat:
                    @"%@\nFrame %u\nGain %g\nCompleted fence %u\nPresented %u\n%@",
                    name, number, frame.gain, frame.fence, self->_presented, failure ?: @"Readback verified"];
                [self setBusy:NO];
            }];
        });
    });
}
@end

int main() {
    appStartNS = staticLaunchTimeNS();
    @autoreleasepool {
        NSArray<NSString *> *arguments = NSProcessInfo.processInfo.arguments;
        if (arguments.count > 1 && [arguments[1] hasPrefix:@"--generated-"])
            return runGenerated(arguments);
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:[arguments containsObject:@"--smoke-runtime"] ?
            NSApplicationActivationPolicyAccessory : NSApplicationActivationPolicyRegular];
        __attribute__((objc_precise_lifetime)) LiveApp *delegate = [LiveApp new];
        NSApp.delegate = delegate;
        [NSApp run];
    }
}
