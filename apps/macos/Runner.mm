#import "Runner.h"
#include "macos/runtime_channel.hpp"
#include "runtime/selected_executable.hpp"
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>

using namespace ps5::macos;

static NSTask *workerTask(NSString *executable, NSArray<NSString *> *arguments, NSString *selected) {
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:executable];
    task.arguments = arguments;
    // Finder launches do not inherit a shell's CMake search path. Qualification
    // invokes ctest by name, so prefer the copy from this build.
    NSMutableDictionary *environment = NSProcessInfo.processInfo.environment.mutableCopy;
    environment[@"PATH"] = [@CTEST_DIRECTORY stringByAppendingFormat:@":%@", environment[@"PATH"] ?: @"/usr/bin:/bin"];
    // Never inherit a previous selection or mutate the app's environment.
    environment[@"PS5_SELECTED_EXECUTABLE_SHA256"] = selected;
    task.environment = environment;
    task.standardOutput = [NSPipe pipe];
    task.standardInput = NSFileHandle.fileHandleWithNullDevice;
    // ps5_live writes qualification logs to stderr. Only stdout is a report.
    task.standardError = NSFileHandle.fileHandleWithNullDevice;
    return task;
}

uint64_t staticLaunchTimeNS() {
#if defined(STATIC_PYTHON) && defined(STATIC_PREBUILD) && defined(STATIC_BUILD)
    const char *timing = std::getenv("PS5_ARM_LAUNCH_TIMING");
    // Match Python's Darwin monotonic_ns (mach_absolute_time, excluding sleep).
    if (timing && std::string_view(timing) == "1" && ps5::runtime::static_selection_enabled())
        return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#endif
    return 0;
}

// Drain stderr independently of stdout, including while the helper waits for
// a selection. Discard private diagnostics and any incomplete or oversized line.
static void forwardTimings(NSPipe *pipe) {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        int fd = pipe.fileHandleForReading.fileDescriptor;
        char bytes[8192], line[4096];
        size_t size = 0;
        for (;;) {
            ssize_t count = read(fd, bytes, sizeof bytes);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) break;
            for (ssize_t i = 0; i < count; ++i) {
                if (size < sizeof line) line[size++] = bytes[i];
                if (bytes[i] != '\n') continue;
                std::string_view record(line, size);
                if (size < sizeof line && (record.starts_with("ARM_PREBUILD ") ||
                                           record.starts_with("ARM_LAUNCH ")))
                    std::fwrite(line, 1, size, stderr);
                size = 0;
            }
        }
    });
}

@implementation PS5Runner {
    std::shared_ptr<GuestKeyboard> _keyboard;
    std::shared_ptr<RuntimeChannel> _runtime;
    NSTask *_active;
    NSTask *_standby;
    NSFileHandle *_request;
    BOOL _stopRequested;
}

// https://github.com/coma8765/gta5-port-macos/blob/master/docs/architecture/STATIC_COMPILATION_ARCHITECTURE.md#selection-and-launch
- (void)preload {
#if defined(STATIC_PYTHON) && defined(STATIC_PREBUILD) && defined(STATIC_BUILD)
    if (_standby || !ps5::runtime::static_selection_enabled()) return;
    const auto begin = staticLaunchTimeNS();
    NSTask *task = workerTask(@STATIC_PYTHON, @[@"-B", @STATIC_PREBUILD, @"--build-dir",
                                                @STATIC_BUILD, @"--standby"], nil);
    NSPipe *input = [NSPipe pipe];
    task.standardInput = input;
    // An import failure or a concurrent Stop can close the reader before us.
    if (fcntl(input.fileHandleForWriting.fileDescriptor, F_SETNOSIGPIPE, 1) == -1) return;
    NSPipe *timings = nil;
    if (begin) {
        timings = [NSPipe pipe];
        task.standardError = timings;
        NSMutableDictionary *env = task.environment.mutableCopy;
        env[@"PS5_ARM_SPAWN_NS"] = @(staticLaunchTimeNS()).stringValue;
        task.environment = env;
    }
    if (![task launchAndReturnError:nil]) return;
    if (timings) {
        std::fprintf(stderr, "ARM_APP spawn_ms=%.3f\n", (staticLaunchTimeNS() - begin) / 1e6);
        forwardTimings(timings);
    }
    _standby = task;
    _request = input.fileHandleForWriting;
#endif
}

- (instancetype)init {
    if ((self = [super init])) [self preload];
    return self;
}

- (void)dealloc {
    // EOF without a selection releases an unused standby.
    [_request closeFile];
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

    NSTask *task;
    NSFileHandle *request = nil;
    NSData *selection = nil;
    if (arguments.count == 3 && [arguments[0] isEqual:@"--window"] &&
        [arguments[2] isEqual:@"--auto"] && ps5::runtime::static_selection_enabled()) {
        if (!keyboard && !runtime && [arguments[1] hasPrefix:@"/"] && executableSHA256.length == 64) {
            NSMutableDictionary *payload = [@{@"source": arguments[1], @"selected": executableSHA256} mutableCopy];
            if (_launchNS) {
                payload[@"selection_ns"] = @(_selectionNS ?: _launchNS);
                payload[@"launch_ns"] = @(_launchNS);
                _selectionNS = _launchNS = 0;
            }
            selection = [NSJSONSerialization dataWithJSONObject:payload options:0 error:nil];
        }
        if (!selection.length || selection.length > 32768 || !_standby) {
            NSString *reason = _standby ? @"invalid_selection" : @"static_preparation_unavailable";
            [self preload];
            dispatch_async(dispatch_get_main_queue(), ^{ completion(nil, reason, NO); });
            return;
        }
        // The helper execs the signed worker in place. Stop, pause and report
        // draining all follow this single task across preparation and play.
        task = _standby;
        request = _request;
        _standby = nil;
        _request = nil;
    } else {
        task = workerTask(executable, arguments, executableSHA256);
    }
    NSPipe *output = task.standardOutput;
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
    if (!request && ![task launchAndReturnError:nil]) {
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
        // Keep pipe backpressure off the main queue. Drain stdout even
        // if the helper exited during its imports and rejected the write.
        const BOOL sent = !request || [request writeData:selection error:nil];
        [request closeFile];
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
            else if (!sent) error = @"static_preparation_unavailable";
            else if (!report) error = @"invalid_report";
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            [self detachKeyboard];
            self->_runtime.reset();
            self->_paused = NO;
            self->_active = nil;
            if (request) [self preload];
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
