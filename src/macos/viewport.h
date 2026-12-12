#pragma once
#import <MetalKit/MetalKit.h>
#include "presenter.hpp"

// Main thread only. The view owns a copy of the submitted pixels.
@interface PS5Viewport : MTKView
// A nil error means both GPU completion and a positive presentation timestamp.
- (void)presentFrame:(const DisplayFrame&)frame completion:(void (^)(NSString *error))completion;
// Hide the frame, discard its pixels and cancel any outstanding callback.
- (void)reset;
@end
