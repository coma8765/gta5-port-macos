#import "controller.h"

#include <algorithm>
#include <cmath>

using namespace ps5::macos;

namespace {
ControllerState readProfile(GCExtendedGamepad *p) {
    auto scale = [](float value) -> uint8_t {
        return std::lround(std::clamp(value, 0.f, 1.f) * 255);
    };
    ControllerState state;
    state.lx = scale((1 + p.leftThumbstick.xAxis.value) / 2);
    state.ly = scale((1 - p.leftThumbstick.yAxis.value) / 2);
    state.rx = scale((1 + p.rightThumbstick.xAxis.value) / 2);
    state.ry = scale((1 - p.rightThumbstick.yAxis.value) / 2);
    state.l2 = scale(p.leftTrigger.value);
    state.r2 = scale(p.rightTrigger.value);

    // Match the physical positions and Pad bits used by GuestKeyboard.
    if (p.leftThumbstickButton.pressed) state.buttons |= 0x0002;
    if (p.rightThumbstickButton.pressed) state.buttons |= 0x0004;
    if (p.buttonMenu.pressed) state.buttons |= 0x0008;
    if (p.dpad.up.pressed) state.buttons |= 0x0010;
    if (p.dpad.right.pressed) state.buttons |= 0x0020;
    if (p.dpad.down.pressed) state.buttons |= 0x0040;
    if (p.dpad.left.pressed) state.buttons |= 0x0080;
    if (p.leftTrigger.pressed) state.buttons |= 0x0100;
    if (p.rightTrigger.pressed) state.buttons |= 0x0200;
    if (p.leftShoulder.pressed) state.buttons |= 0x0400;
    if (p.rightShoulder.pressed) state.buttons |= 0x0800;
    if (p.buttonY.pressed) state.buttons |= 0x1000;
    if (p.buttonB.pressed) state.buttons |= 0x2000;
    if (p.buttonA.pressed) state.buttons |= 0x4000;
    if (p.buttonX.pressed) state.buttons |= 0x8000;
    if (p.buttonOptions.pressed) state.buttons |= 0x00100000;
    return state;
}
}

@implementation PS5ControllerInput {
    std::shared_ptr<GuestKeyboard> _keyboard;
    GCController *_selected;
    GCExtendedGamepadValueChangedHandler _handler;
    uint64_t _generation;
}

- (instancetype)initWithKeyboard:(std::shared_ptr<GuestKeyboard>)keyboard {
    if ((self = [super init])) _keyboard = std::move(keyboard);
    return self;
}

- (void)dealloc {
    if (_selected.extendedGamepad.valueChangedHandler == _handler)
        _selected.extendedGamepad.valueChangedHandler = nil;
    if (_selected) _keyboard->controller({}, true);
}

- (void)selectFrom:(NSArray<GCController *> *)controllers {
    if (_selected && [controllers containsObject:_selected]) return;
    if (_selected) {
        if (_selected.extendedGamepad.valueChangedHandler == _handler)
            _selected.extendedGamepad.valueChangedHandler = nil;
        ++_generation;
        _handler = nil;
        _selected = nil;
        _keyboard->controller({}, true);
    }
    for (GCController *controller in controllers) {
        auto profile = controller.extendedGamepad;
        if (!profile) continue;
        _selected = controller;
        // The framework defaults to the main queue. Reject a delayed
        // callback even when the same controller is selected again.
        __weak PS5ControllerInput *weakInput = self;
        const auto generation = _generation;
        __block auto held = readProfile(profile).buttons;
        __block auto previous = held;
        __block auto reset = _keyboard->resetCount();
        _handler = ^(GCExtendedGamepad *pad, GCControllerElement *) {
            auto input = weakInput;
            if (!input || input->_generation != generation || input->_selected.extendedGamepad != pad) return;
            auto state = readProfile(pad);
            // Pause can reset input without detaching this adapter. Mask
            // what was held before reset, not a fresh press in this event.
            if (reset != input->_keyboard->resetCount()) {
                reset = input->_keyboard->resetCount();
                held = previous;
            }
            previous = state.buttons;
            held &= state.buttons;
            state.buttons &= ~held;
            if (held & 0x100) state.l2 = 0;
            if (held & 0x200) state.r2 = 0;
            input->_keyboard->controller(state);
        };
        profile.valueChangedHandler = _handler;
        break;
    }
}
@end
