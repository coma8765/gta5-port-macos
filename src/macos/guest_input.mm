#import "guest_input.h"

@implementation PS5GuestInputView {
    std::shared_ptr<ps5::macos::GuestKeyboard> _keyboard;
    id _releaseMonitor;
}

- (instancetype)initWithFrame:(NSRect)frame {
    if ((self = [super initWithFrame:frame]))
        _keyboard = std::make_shared<ps5::macos::GuestKeyboard>();
    return self;
}

- (instancetype)initWithCoder:(NSCoder *)coder {
    if ((self = [super initWithCoder:coder]))
        _keyboard = std::make_shared<ps5::macos::GuestKeyboard>();
    return self;
}

- (void)stopMonitoringReleases {
    if (_releaseMonitor) {
        [NSEvent removeMonitor:_releaseMonitor];
        _releaseMonitor = nil;
    }
}

- (void)dealloc {
    [self stopMonitoringReleases];
    if (_keyboard) _keyboard->reset();
}

- (std::shared_ptr<ps5::macos::GuestKeyboard>)keyboard {
    return _keyboard;
}

- (BOOL)acceptsFirstResponder { return YES; }

- (void)mouseDown:(NSEvent *)event {
    [self.window makeFirstResponder:self];
}

- (void)clearKeys:(NSNotification *)notification {
    _keyboard->reset();
}

- (void)viewWillMoveToWindow:(NSWindow *)window {
    auto center = NSNotificationCenter.defaultCenter;
    [self stopMonitoringReleases];
    if (self.window) {
        [center removeObserver:self name:NSApplicationDidResignActiveNotification object:nil];
        [center removeObserver:self name:NSWindowDidResignKeyNotification object:self.window];
        [center removeObserver:self name:NSWindowWillCloseNotification object:self.window];
        _keyboard->reset();
    }
    [super viewWillMoveToWindow:window];
    if (window) {
        // AppKit can consume Command-modified key ups before the responder
        // sees them. Only release the matching key in this focused view.
        __weak PS5GuestInputView *weakView = self;
        _releaseMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyUp
            handler:^NSEvent *(NSEvent *event) {
                PS5GuestInputView *view = weakView;
                if (view && (event.modifierFlags & NSEventModifierFlagCommand) &&
                    NSApp.active && event.window == view.window && view.window.isKeyWindow &&
                    view.window.firstResponder == view && !view.isHiddenOrHasHiddenAncestor)
                    view->_keyboard->key(event.keyCode, false);
                return event;
            }];
        [center addObserver:self selector:@selector(clearKeys:)
                       name:NSApplicationDidResignActiveNotification object:nil];
        [center addObserver:self selector:@selector(clearKeys:)
                       name:NSWindowDidResignKeyNotification object:window];
        [center addObserver:self selector:@selector(clearKeys:)
                       name:NSWindowWillCloseNotification object:window];
    }
}

- (void)viewDidHide {
    [super viewDidHide];
    _keyboard->reset();
}

- (BOOL)resignFirstResponder {
    if (![super resignFirstResponder]) return NO;
    _keyboard->reset();
    return YES;
}

- (void)keyDown:(NSEvent *)event {
    const auto shortcuts = NSEventModifierFlagCommand | NSEventModifierFlagControl | NSEventModifierFlagOption;
    if (!NSApp.active || !self.window.isKeyWindow || self.window.firstResponder != self || self.isHiddenOrHasHiddenAncestor ||
        (event.modifierFlags & shortcuts) || !_keyboard->key(event.keyCode, true, event.isARepeat))
        [super keyDown:event];
}

- (void)keyUp:(NSEvent *)event {
    if (!_keyboard->key(event.keyCode, false)) [super keyUp:event];
}
@end
