#import "Runner.h"
#include "macos/runtime_channel.hpp"
#include <cerrno>
#include <cstdio>
#include <unistd.h>

using namespace ps5::macos;

@implementation PS5Runner {
    std::shared_ptr<GuestKeyboard> _keyboard;
    std::shared_ptr<RuntimeChannel> _runtime;
    NSTask *_active;
    BOOL _stopRequested;
}

- (void)run:(NSString *)executable arguments:(NSArray<NSString *> *)arguments
 completion:(void (^)(NSDictionary *, NSString *, BOOL))completion {
    [self run:executable arguments:arguments keyboard:nullptr completion:completion];
}

- (void)detachKeyboard {
    if (!_keyboard) return;
    _keyboard->reset();
    _keyboard->observe({});
    _keyboard.reset();
}

- (void)run:(NSString *)executable arguments:(NSArray<NSString *> *)arguments
   keyboard:(std::shared_ptr<GuestKeyboard>)keyboard
 completion:(void (^)(NSDictionary *, NSString *, BOOL))completion {
    [self run:executable arguments:arguments keyboard:keyboard runtime:nil completion:completion];
}

- (void)run:(NSString *)executable arguments:(NSArray<NSString *> *)arguments
   keyboard:(std::shared_ptr<GuestKeyboard>)keyboard
    runtime:(void (^)(std::shared_ptr<RuntimeChannel>))runtime
 completion:(void (^)(NSDictionary *, NSString *, BOOL))completion {
    [self run:executable arguments:arguments keyboard:keyboard runtime:runtime selected:nil completion:completion];
}

- (void)run:(NSString *)executable arguments:(NSArray<NSString *> *)arguments
   keyboard:(std::shared_ptr<GuestKeyboard>)keyboard
    runtime:(void (^)(std::shared_ptr<RuntimeChannel>))runtime
   selected:(NSString *)executableSHA256
 completion:(void (^)(NSDictionary *, NSString *, BOOL))completion {
    if (_active) {
        dispatch_async(dispatch_get_main_queue(), ^{ completion(nil, @"busy", NO); });
        return;
    }

    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:executable];
    task.arguments = arguments;
    // Finder launches do not inherit a shell's CMake search path. Qualification
    // invokes ctest by name, so prefer the copy from this build.
    NSMutableDictionary *environment = NSProcessInfo.processInfo.environment.mutableCopy;
    environment[@"PATH"] = [@CTEST_DIRECTORY stringByAppendingFormat:@":%@", environment[@"PATH"] ?: @"/usr/bin:/bin"];
    // Never inherit a previous selection or mutate the app's environment.
    environment[@"PS5_SELECTED_EXECUTABLE_SHA256"] = executableSHA256;
    task.environment = environment;
    NSPipe *output = [NSPipe pipe];
    task.standardOutput = output;
    task.standardInput = NSFileHandle.fileHandleWithNullDevice;
    std::shared_ptr<RuntimeChannel> session;
    if (keyboard || runtime) {
        std::unique_ptr<FILE, decltype(&fclose)> file(tmpfile(), fclose);
        int fd = file ? fileno(file.get()) : -1;
        std::shared_ptr<PadChannel> channel;
        if (runtime) {
            if (!ftruncate(fd, sizeof(RuntimeChannel))) session = map_runtime(fd, true);
            if (session) channel = std::shared_ptr<PadChannel>(session, &session->pad);
        } else if (!ftruncate(fd, sizeof(PadChannel))) {
            channel = map_pad(fd, true);
        }
        int input = channel ? dup(fd) : -1;
        if (input < 0) {
            NSString *reason = runtime ? @"runtime_channel_failed" : @"pad_channel_failed";
            dispatch_async(dispatch_get_main_queue(), ^{ completion(nil, reason, NO); });
            return;
        }
        task.standardInput = [[NSFileHandle alloc] initWithFileDescriptor:input closeOnDealloc:YES];
        task.arguments = [arguments arrayByAddingObject:runtime ? @"--runtime-stdin" : @"--pad-stdin"];
        if (keyboard) {
            _keyboard = keyboard;
            _keyboard->reset();
            _keyboard->observe([channel](auto state, bool reset, bool motion) {
                channel->publish(state, reset, motion);
            });
        }
    }
    // ps5_live writes qualification logs to stderr. Only stdout is a report.
    task.standardError = NSFileHandle.fileHandleWithNullDevice;
    if (![task launchAndReturnError:nil]) {
        [self detachKeyboard];
        dispatch_async(dispatch_get_main_queue(), ^{ completion(nil, @"launch_failed", NO); });
        return;
    }
    _active = task;
    _stopRequested = NO;
    _runtime = session;
    if (runtime) runtime(session);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSMutableData *data = [NSMutableData data];
        NSString *error = nil;
        char bytes[16384];
        int fd = output.fileHandleForReading.fileDescriptor;
        for (;;) {
            ssize_t count = read(fd, bytes, sizeof bytes);
            if (count == 0) break;
            if (count < 0) {
                if (errno == EINTR) continue;
                error = @"read_failed";
                [output.fileHandleForReading closeFile];
                break;
            }
            // Continue draining even after the CLI's report limit is exceeded.
            if (data.length + count > 16 * 1024 * 1024 + 1) error = @"report_limit";
            if (!error) [data appendBytes:bytes length:count];
        }
        [task waitUntilExit];
        NSDictionary *report = nil;
        if (!error) {
            id json = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
            if ([json isKindOfClass:NSDictionary.class]) report = json;
            if (task.terminationReason != NSTaskTerminationReasonExit) error = @"worker_signal";
            else if (task.terminationStatus)
                error = [NSString stringWithFormat:@"worker_exit_%d", task.terminationStatus];
            else if (!report) error = @"invalid_report";
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            [self detachKeyboard];
            self->_runtime.reset();
            self->_paused = NO;
            self->_active = nil;
            // Stop can race delivery of a completed report, including integrity failures.
            BOOL stopped = self->_stopRequested;
            completion(report, stopped && !report ? @"cancelled" : error, stopped);
        });
    });
}

- (BOOL)pause {
    // NSTask counts nested suspensions. Accept exactly one per resume.
    if (_paused || _stopRequested || !_active.running || ![_active suspend]) return NO;
    _paused = YES;
    if (_keyboard) _keyboard->reset();
    return YES;
}

- (BOOL)resume {
    if (!_paused || _stopRequested || !_active.running) return NO;
    // Discard input queued between suspension and AppKit losing focus before
    // letting the worker sample again, including on a failed resume attempt.
    if (_keyboard) _keyboard->reset();
    if (![_active resume]) return NO;
    _paused = NO;
    return YES;
}

- (void)stop {
    if (!_active || _stopRequested) return;
    _stopRequested = YES;
    if (_runtime) _runtime->cancel();
    [self detachKeyboard];
    // Interrupt the task group so qualification and its children stop as well.
    // Keep the slot occupied until the worker has exited.
    NSTask *task = _active;
    // A suspended worker cannot run its cooperative cancellation handler.
    if (_paused && task.running && [task resume]) _paused = NO;
    if (task.running) [task interrupt];
    // A stop can race the creation of a qualification child. Give the
    // cooperative handler time to finish before terminating that same group.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (self->_active != task || !task.running) return;
        if (self->_paused && [task resume]) self->_paused = NO;
        [task terminate];
    });
}
@end
