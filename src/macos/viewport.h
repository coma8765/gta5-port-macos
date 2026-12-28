#pragma once
#import <MetalKit/MetalKit.h>
#include "presenter.hpp"

// Main thread only. One outstanding submission across both paths.
@interface PS5Viewport : MTKView
// A nil error means both GPU completion and a positive presentation timestamp.
- (void)presentFrame:(const DisplayFrame&)frame completion:(void (^)(NSString *error))completion;
// The texture must remain immutable until success. On error or reset,
// abandon it since the GPU may still be reading it. No CPU readback.
- (void)presentTexture:(id<MTLTexture>)texture completion:(void (^)(NSString *error))completion;
// A session drain accounts for conversion even on reset, when there
// will no longer be a presentation acknowledgement.
- (void)presentTexture:(id<MTLTexture>)texture work:(dispatch_group_t)work
            completion:(void (^)(NSString *error))completion;
// Positive native drawable timestamp on success, cleared by reset.
@property(nonatomic, readonly) CFTimeInterval lastPresentedTime;
// Hide the frame, discard its pixels and cancel any outstanding callback.
- (void)reset;
@end
