#import <Foundation/Foundation.h>
#include "macos/guest_keyboard.hpp"
#include <memory>

namespace ps5::macos { class RuntimeChannel; }

// Main thread only. A failed worker can still supply a diagnostic report.
@interface PS5Runner : NSObject
- (void)run:(NSString *)executable arguments:(NSArray<NSString *> *)arguments
 completion:(void (^)(NSDictionary *report, NSString *error, BOOL stopRequested))completion;
- (void)run:(NSString *)executable arguments:(NSArray<NSString *> *)arguments
   keyboard:(std::shared_ptr<ps5::macos::GuestKeyboard>)keyboard
 completion:(void (^)(NSDictionary *report, NSString *error, BOOL stopRequested))completion;
// Called synchronously on successful launch only, before completion.
- (void)run:(NSString *)executable arguments:(NSArray<NSString *> *)arguments
   keyboard:(std::shared_ptr<ps5::macos::GuestKeyboard>)keyboard
    runtime:(void (^)(std::shared_ptr<ps5::macos::RuntimeChannel>))runtime
 completion:(void (^)(NSDictionary *report, NSString *error, BOOL stopRequested))completion;
- (void)run:(NSString *)executable arguments:(NSArray<NSString *> *)arguments
   keyboard:(std::shared_ptr<ps5::macos::GuestKeyboard>)keyboard
    runtime:(void (^)(std::shared_ptr<ps5::macos::RuntimeChannel>))runtime
   selected:(NSString *)executableSHA256
 completion:(void (^)(NSDictionary *report, NSString *error, BOOL stopRequested))completion;
// Suspending a worker does not extend any wall-clock deadline.
@property(nonatomic, readonly, getter=isPaused) BOOL paused;
- (BOOL)pause;
- (BOOL)resume;
- (void)stop;
@end

NSString *startupDescription(NSString *launchFlag);
NSString *diagnostics(NSDictionary *report, NSString *error, BOOL stopRequested);
BOOL expectedLaunchStop(NSDictionary *report, NSString *error, BOOL stopRequested);
