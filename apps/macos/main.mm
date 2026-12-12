#import "Runner.h"
#include "StartupModes.hpp"
#import "macos/viewport.h"
#include "gpu/commands.hpp"
#include "samples.hpp"

static NSString *draw(NSInteger index, DisplayFrame& frame) try {
    int rc;
#ifdef LIVE_RUNNER
    if (index >= 2) rc = generated_frame(DRAW_DIRECTORY, index == 2 ? 'A' : 'B', frame);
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

@interface LiveApp : NSObject <NSApplicationDelegate, NSWindowDelegate>
@end

@implementation LiveApp {
    NSWindow *_window;
    PS5Viewport *_viewport;
    NSTextField *_path, *_status, *_caption, *_scope;
    NSTextView *_details;
    NSButton *_open, *_inspect, *_check, *_prepare, *_launch, *_stop, *_draw;
    NSPopUpButton *_mode, *_sample;
    PS5Runner *_runner;
    NSURL *_source;
    BOOL _busy, _quitting;
    NSObject *_activeSample;
    unsigned _submitted, _presented;
    presentation::Clock::time_point _visibilityDeadline;
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    _runner = [PS5Runner new];
    NSMenu *menu = [NSMenu new];
    NSMenu *app = [NSMenu new];
    [menu addItemWithTitle:@"" action:NULL keyEquivalent:@""].submenu = app;
    [app addItemWithTitle:@"Show Window" action:@selector(showWindow:) keyEquivalent:@"1"].target = self;
    [app addItemWithTitle:@"Quit PS5 Live" action:@selector(terminate:) keyEquivalent:@"q"];
    NSApp.mainMenu = menu;

    _window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 980, 618)
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable |
                  NSWindowStyleMaskMiniaturizable backing:NSBackingStoreBuffered defer:NO];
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
        heading(@"Bounded startup"), _mode, _scope, row(@[_launch, _stop]), _status, scroll,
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
    _caption = [NSTextField labelWithString:_viewport.device ? @"No frame submitted" : @"Metal unavailable"];
    _caption.alignment = NSTextAlignmentCenter;
    [root addSubview:_caption];
    [self windowDidResize:notification];
    [self setBusy:NO];
    BOOL smoke = [NSProcessInfo.processInfo.arguments containsObject:@"--smoke"];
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
    [_window center];
    [self showWindow:nil];
    [NSApp activate];
    if (smoke) {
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

// Explicit display test. Exercise the same controls as a user without opening a source.
- (void)smoke {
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

- (void)windowDidResize:(NSNotification *)notification {
    NSSize size = _window.contentView.bounds.size;
    CGFloat width = size.width - 380;
    CGFloat side = MIN(width, size.height - 72);
    _viewport.frame = NSMakeRect(360 + (width-side)/2, 52 + (size.height-72-side)/2, side, side);
    _caption.frame = NSMakeRect(350, 16, width + 20, 22);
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
    _open.enabled = !busy;
    _inspect.enabled = _check.enabled = !busy && _source;
    _draw.enabled = _sample.enabled = !busy && _viewport.device;
#ifdef LIVE_RUNNER
    _prepare.enabled = _launch.enabled = _mode.enabled = !busy && _source &&
        !_source.hasDirectoryPath;
#else
    _prepare.enabled = _launch.enabled = _mode.enabled = NO;
#endif
    _stop.enabled = busy;
    if (!busy && _quitting) [NSApp replyToApplicationShouldTerminate:YES];
}

- (void)open:(id)sender {
    NSOpenPanel *picker = NSOpenPanel.openPanel;
    picker.canChooseDirectories = YES;
    [picker beginSheetModalForWindow:_window completionHandler:^(NSModalResponse result) {
        if (result != NSModalResponseOK) return;
        self->_source = picker.URL;
        self->_path.stringValue = self->_source.lastPathComponent;
        self->_path.toolTip = self->_source.path;
        [self run:self->_inspect];
    }];
}

- (void)modeChanged:(id)sender {
    NSInteger index = _mode.indexOfSelectedItem;
    if (index < 0 || index >= (NSInteger)startupModes.size()) return;
    const auto& mode = startupModes[index];
    _scope.stringValue = startupDescription(@(mode.launch));
    _prepare.toolTip = @(mode.prepare);
    _launch.toolTip = @(mode.launch);
}

- (void)run:(NSButton *)sender {
    if (_busy || !_source) return;
    NSString *worker = @STATIC_RUNNER;
    NSString *operation = sender.title;
    NSArray *args = @[sender == _check ? @"check" : @"inspect", _source.path, @"--json"];
#ifdef LIVE_RUNNER
    if (sender == _launch || sender == _prepare) {
        worker = @LIVE_RUNNER;
        NSInteger index = _mode.indexOfSelectedItem;
        if (index < 0 || index >= (NSInteger)startupModes.size()) return;
        const auto& mode = startupModes[index];
        operation = [NSString stringWithFormat:@"%@ · %@", sender.title, @(mode.title)];
        args = @[_source.path, @(sender == _prepare ? mode.prepare : mode.launch)];
    }
#endif
    [_viewport reset];
    _caption.stringValue = @"No frame submitted";
    [self setBusy:YES];
    _status.stringValue = sender == _launch ? @"Qualifying CPU and starting guest…" :
        [sender.title stringByAppendingString:@"…"];
    NSString *invocation = [args componentsJoinedByString:@"\n"];
    _details.string = invocation;
    auto start = presentation::Clock::now();
    NSTimer *timer = [NSTimer scheduledTimerWithTimeInterval:1 repeats:YES block:^(NSTimer *) {
        auto elapsed = std::chrono::duration<double>(presentation::Clock::now() - start);
        self->_details.string = [NSString stringWithFormat:@"%@\n\nWorker elapsed  %.0f s", invocation, elapsed.count()];
    }];
    [_runner run:worker arguments:args completion:^(NSDictionary *report, NSString *error, BOOL stopRequested) {
        [timer invalidate];
        self->_details.string = [NSString stringWithFormat:@"%@\n\n%@", operation,
            diagnostics(report, error, stopRequested)];
        [self->_details scrollRangeToVisible:NSMakeRange(0, 0)];
        self->_status.stringValue = report[@"reason"] ?: error ?: @"Finished";
        [self setBusy:NO];
    }];
}

- (void)stop:(id)sender {
    if (!_stop.enabled) return;
    _stop.enabled = NO;
    _status.stringValue = @"Stopping…";
    [_runner stop];
}

- (void)windowWillClose:(NSNotification *)notification {
    if (!_activeSample) {
        [self stop:nil];
        return;
    }
    _activeSample = nil;
    [_viewport reset];
    _caption.stringValue = @"No frame submitted";
    _status.stringValue = @"Sample cancelled";
    [self setBusy:NO];
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)sender {
    if (!_busy) return NSTerminateNow;
    _quitting = YES;
    [self stop:nil];
    return NSTerminateLater;
}

- (void)drawSample:(id)sender {
    if (_busy) return;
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
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        __attribute__((objc_precise_lifetime)) LiveApp *delegate = [LiveApp new];
        NSApp.delegate = delegate;
        [NSApp run];
    }
}
