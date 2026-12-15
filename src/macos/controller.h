#pragma once
#import <GameController/GameController.h>

#include "guest_keyboard.hpp"
#include <memory>

// Main thread only. One active extended profile per focused view.
@interface PS5ControllerInput : NSObject
- (instancetype)initWithKeyboard:(std::shared_ptr<ps5::macos::GuestKeyboard>)keyboard;
- (void)selectFrom:(NSArray<GCController *> *)controllers;
@end
