#pragma once
#import "macos/viewport.h"
#include "macos/runtime_channel.hpp"

@interface PS5RuntimeDisplay : NSObject
- (instancetype)initWithViewport:(PS5Viewport *)view
                         channel:(std::shared_ptr<ps5::macos::RuntimeChannel>)channel
                       generated:(BOOL)generated
                          resize:(void (^)(NSSize))resize
                          update:(void (^)(NSDictionary *stats))update
                         failure:(void (^)(NSString *reason))failure;
@property(nonatomic) BOOL paused;
- (void)drain:(void (^)(void))finished;
- (void)stop;
@end
