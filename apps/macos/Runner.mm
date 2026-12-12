#import "Runner.h"
#include <cerrno>
#include <unistd.h>

@implementation PS5Runner {
    NSTask *_active;
    BOOL _stopRequested;
}

- (void)run:(NSString *)executable arguments:(NSArray<NSString *> *)arguments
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
    task.environment = environment;
    NSPipe *output = [NSPipe pipe];
    task.standardOutput = output;
    task.standardInput = NSFileHandle.fileHandleWithNullDevice;
    // ps5_live writes qualification logs to stderr. Only stdout is a report.
    task.standardError = NSFileHandle.fileHandleWithNullDevice;
    if (![task launchAndReturnError:nil]) {
        dispatch_async(dispatch_get_main_queue(), ^{ completion(nil, @"launch_failed", NO); });
        return;
    }
    _active = task;
    _stopRequested = NO;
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
            self->_active = nil;
            // Stop can race delivery of a completed report, including integrity failures.
            BOOL stopped = self->_stopRequested;
            completion(report, stopped && !report ? @"cancelled" : error, stopped);
        });
    });
}

- (void)stop {
    if (!_active || _stopRequested) return;
    _stopRequested = YES;
    // Interrupt the task group so qualification and its children stop as well.
    // Keep the slot occupied until the worker has exited.
    NSTask *task = _active;
    if (task.running) [task interrupt];
    // A stop can race the creation of a qualification child. Give the
    // cooperative handler time to finish before terminating that same group.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (self->_active == task && task.running) [task terminate];
    });
}
@end
