#pragma once
#import "macos/viewport.h"
#include "macos/runtime_channel.hpp"

struct RuntimeResources {
    std::weak_ptr<void> executor;
    __weak id<MTLTexture> textures[2]{};
    bool released() const { return executor.expired() && !textures[0] && !textures[1]; }
};

@interface PS5RuntimeDisplay : NSObject
- (instancetype)initWithViewport:(PS5Viewport *)view
                         channel:(std::shared_ptr<ps5::macos::RuntimeChannel>)channel
                       generated:(BOOL)generated
                          resize:(void (^)(NSSize))resize
                          update:(void (^)(NSDictionary *stats))update
                         failure:(void (^)(NSString *reason))failure;
@property(nonatomic) BOOL paused;
- (void)drain:(void (^)(void))finished;
- (RuntimeResources)resources;
- (void)stop;
@end
