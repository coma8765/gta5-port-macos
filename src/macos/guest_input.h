#pragma once
#import <AppKit/AppKit.h>

#include "guest_keyboard.hpp"
#include <memory>

// A content view for the live guest window. Add the display as a subview
// and make this view first responder. Retain the keyboard on the guest
// thread, never the AppKit view. All responder methods run on the main thread.
@interface PS5GuestInputView : NSView
- (std::shared_ptr<ps5::macos::GuestKeyboard>)keyboard;
@end
