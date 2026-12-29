#import "Runner.h"
#import "GeneratedReport.h"
#include "StartupModes.hpp"
#include "macos/runtime_channel.hpp"
#include <fcntl.h>
#include <thread>
#include <spawn.h>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

// Simulate qualification. The parent handles interruption cooperatively and
// stays alive until the child exits. A parent-only signal would hang the test.
static volatile sig_atomic_t interrupted;

static int qualify(bool withReport) {
    signal(SIGINT, [](int) { interrupted = 1; });
    char path[] = "/bin/sleep", seconds[] = "30";
    char *args[] = {path, seconds, nullptr};
    pid_t pid;
    if (posix_spawn(&pid, path, nullptr, nullptr, args, environ)) return 1;
    while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    if (withReport && interrupted) {
        puts(R"({"reason":"source_changed","source_unchanged":false,"executed":true,"dispatch_count":1})");
        return 1;
    }
    return 0;
}

// A separate rendezvous file lets both sides stop polling the Pad while
// AppKit suspends the worker, resumes it and delivers an entire new tap.
static bool awaitMarker(int fd, char expected) {
    using namespace std::chrono;
    auto end = steady_clock::now() + seconds(3);
    do {
        char marker{};
        if (pread(fd, &marker, 1, 0) == 1 && marker == expected) return true;
        std::this_thread::yield();
    } while (steady_clock::now() < end);
    return false;
}

int main(int argc, char **argv) {
    if (argc == 3 && std::string_view(argv[2]) == "--runtime-stdin") {
        using namespace std::chrono;
        auto channel = ps5::macos::map_runtime(STDIN_FILENO, false);
        if (!channel || channel->submitted()) return 1;
        ps5::macos::PadChannel::Cursor cursor;
        auto end = steady_clock::now() + seconds(2);
        while (channel->pad.sample(cursor, 1).buttons != 0x4000) {
            if (steady_clock::now() >= end) return 1;
            std::this_thread::yield();
        }
        if (!channel->publish({ps5::gpu::Origin::generated, 1, 1, 0x4000, {0x100, {42}}},
                              {0x2000, 0x3000})) return 1;
        puts(R"({"runtime":"pass"})");
        return 0;
    }
    if (argc == 4 && std::string_view(argv[1]) == "held" && std::string_view(argv[3]) == "--pad-stdin") {
        auto sample = ps5::macos::pad_source(STDIN_FILENO);
        if (!sample) return 1;
        using namespace std::chrono;
        auto end = steady_clock::now() + seconds(3);
        while (sample().buttons != 0x4000) {
            if (steady_clock::now() >= end) return 1;
            std::this_thread::yield();
        }
        int fd = open(argv[2], O_RDWR);
        if (fd < 0 || pwrite(fd, "H", 1, 0) != 1 || !awaitMarker(fd, 'T')) return 1;
        close(fd);
        auto released = sample().buttons;
        auto pressed = sample().buttons;
        auto lifted = sample().buttons;
        printf(R"({"buttons":[%u,%u,%u]})", released, pressed, lifted);
        return 0;
    }
    // Run a second process through the real NSTask transport. A launch
    // starts with a fresh channel even if its predecessor held a key.
    if (argc == 3 && std::string_view(argv[2]) == "--pad-stdin") {
        auto sample = ps5::macos::pad_source(STDIN_FILENO);
        if (!sample) return 1;
        if (std::string_view(argv[1]) == "resume") {
            // Return is sent after resume. A may have been seen before pause,
            // but Space during pause must never reach this worker.
            using namespace std::chrono;
            auto end = steady_clock::now() + seconds(3);
            for (;;) {
                auto state = sample();
                if (state.buttons == 8 && state.left_x == 128) break;
                if (state.buttons || steady_clock::now() > end) return 1;
                std::this_thread::sleep_for(milliseconds(1));
            }
        } else if (std::string_view(argv[1]) == "tap") {
            using namespace std::chrono;
            auto end = steady_clock::now() + seconds(2);
            uint64_t last = 0;
            for (auto [buttons, x] : {std::pair{0, 0}, {16, 0}, {0x4010, 0}, {16, 0}, {0, 0}}) {
                for (;;) {
                    auto state = sample();
                    if (!state.timestamp || state.timestamp < last || steady_clock::now() > end) return 1;
                    last = state.timestamp;
                    if (state.buttons == buttons && state.left_x == x) break;
                    std::this_thread::sleep_for(milliseconds(1));
                }
            }
        } else {
            auto state = sample();
            if (state.buttons || state.left_x != 128) return 1;
        }
        puts(R"({"pad":"pass"})");
        return 0;
    }
    if (argc == 2) return qualify(std::string_view(argv[1]) == "report");
    if (argc != 4) return 1;
    @autoreleasepool {
        NSArray *prepare = @[@"--prepare-session", @"--prepare-launch", @"--prepare", @"--prepare", @"--prepare-atexit", @"--prepare-dt-init", @"--prepare-main", @"--prepare-game-intent", @"--prepare-video-out", @"--prepare-user-service", @"--prepare-pad-init", @"--prepare-initial-user", @"--prepare-pad-open", @"--prepare-pad-info", @"--prepare-copy", @"--prepare-sysmodule", @"--prepare-ngs2-query", @"--prepare-allocate", @"--prepare-ngs2-create", @"--prepare-sampler", @"--prepare-submixer", @"--prepare-voices",
                            @"--prepare-outputs", @"--prepare-threads", @"--prepare-records", @"--prepare-dialogs",
                            @"--prepare-missing", @"--prepare-registration", @"--prepare-graphics", @"--prepare-agc",
                            @"--prepare-defaults",
                            @"--prepare-driver",
                            @"--prepare-direct",
                            @"--prepare-buffers",
                            @"--prepare-sync-buffer",
                            @"--prepare-display-buffers",
                            @"--prepare-display-attributes",
                            @"--prepare-register-buffers",
                            @"--prepare-create-shader",
                            @"--prepare-callback-table",
                            @"--prepare-frequency",
                            @"--prepare-resource-fill",
                            @"--prepare-resource-lookups",
                            @"--prepare-bulk-copy",
                            @"--prepare-application-storage",
                            @"--prepare-worker-group",
                            @"--prepare-image-header",
                            @"--prepare-image-inflate",
                            @"--prepare-image-pixels",
                            @"--prepare-texture-upload"];
        NSArray *launch = @[@"--auto", @"--execute-launch", @"--execute", @"--execute-init-env", @"--execute-atexit", @"--execute-dt-init", @"--execute-main", @"--execute-game-intent", @"--execute-video-out", @"--execute-user-service", @"--execute-pad-init", @"--execute-initial-user", @"--execute-pad-open", @"--execute-pad-info", @"--execute-copy", @"--execute-sysmodule", @"--execute-ngs2-query", @"--execute-allocate", @"--execute-ngs2-create", @"--execute-sampler", @"--execute-submixer", @"--execute-voices",
                            @"--execute-outputs", @"--execute-threads", @"--execute-records", @"--execute-dialogs",
                            @"--execute-missing", @"--execute-registration", @"--execute-graphics", @"--execute-agc",
                            @"--execute-defaults",
                            @"--execute-driver",
                            @"--execute-direct",
                            @"--execute-buffers",
                            @"--execute-sync-buffer",
                            @"--execute-display-buffers",
                            @"--execute-display-attributes",
                            @"--execute-register-buffers",
                            @"--execute-create-shader",
                            @"--execute-callback-table",
                            @"--execute-frequency",
                            @"--execute-resource-fill",
                            @"--execute-resource-lookups",
                            @"--execute-bulk-copy",
                            @"--execute-application-storage",
                            @"--execute-worker-group",
                            @"--execute-image-header",
                            @"--execute-image-inflate",
                            @"--execute-image-pixels",
                            @"--execute-texture-upload"];
        if (startupModes.size() != launch.count) return 1;
        for (size_t i = 0; i < startupModes.size(); ++i) {
            if (![prepare[i] isEqual:@(startupModes[i].prepare)] ||
                ![launch[i] isEqual:@(startupModes[i].launch)]) return 1;
        }
        NSDictionary *boundary = @{@"executed": @YES, @"verified": @NO, @"video_buffers_registered": @YES,
            @"graphics_submission": @"not_reached", @"reason": @"unresolved_call", @"provider": @"Example",
            @"target": @"next", @"slot": @10, @"fault_address": @1024};
        NSString *blocked = diagnostics(boundary, @"worker_exit_1", NO);
        for (NSString *field in @[@"reason  unresolved_call", @"provider  Example", @"target  next",
                                  @"slot  10", @"fault_address  0x400", @"graphics_submission  not_reached"])
            if (![blocked containsString:field]) return 1;
        if ([blocked containsString:@"submission decoded"]) return 1;
        NSMutableDictionary *restart = boundary.mutableCopy;
        restart[@"source_unchanged"] = @YES;
        restart[@"texture_source_released"] = @YES;
        restart[@"continued_libc_calls"] = @23;
        NSString *released = diagnostics(restart, @"worker_exit_1", NO);
        if (![released hasPrefix:@"Texture uploaded and source pixels released"] ||
            ![released containsString:@"continued_libc_calls  23"] ||
            ![released containsString:@"verified  no"]) return 1;
        if (!expectedLaunchStop(restart, @"worker_exit_1", NO) ||
            expectedLaunchStop(restart, @"worker_exit_1", YES) ||
            expectedLaunchStop(restart, @"worker_signal", NO) || expectedLaunchStop(restart, nil, NO)) return 1;
        restart[@"reason"] = @"service_boundary";
        if (!expectedLaunchStop(restart, @"worker_exit_1", NO)) return 1;
        for (NSString *field in @[@"executed", @"source_unchanged", @"texture_source_released", @"verified", @"reason"]) {
            NSMutableDictionary *failed = restart.mutableCopy;
            failed[field] = [field isEqual:@"reason"] ? (id)@"deadline" : @(![restart[field] boolValue]);
            if (expectedLaunchStop(failed, @"worker_exit_1", NO)) return 1;
        }
        if ([released containsString:@"continued_texture_"]) return 1;
        restart[@"continued_texture_calls"] = @37;
        restart[@"continued_texture_rows"] = @24;
        restart[@"continued_texture_uploads"] = @0;
        NSString *partialUpload = diagnostics(restart, @"worker_exit_1", NO);
        if (![partialUpload hasPrefix:@"Texture uploaded and source pixels released"] ||
            ![partialUpload containsString:@"continued_texture_uploads  0"]) return 1;
        NSMutableDictionary *mismatch = restart.mutableCopy;
        mismatch[@"joined_workers"] = @1;
        mismatch[@"decoded_streams"] = @3;
        mismatch[@"reason"] = @"texture_upload_mismatch";
        NSString *failure = diagnostics(mismatch, @"worker_exit_1", NO);
        if (expectedLaunchStop(mismatch, @"worker_exit_1", NO) ||
            ![failure hasPrefix:@"Texture upload verification failed"] ||
            ![failure containsString:@"reason  texture_upload_mismatch"]) return 1;
        restart[@"execution_slices"] = @4;
        restart[@"continued_texture_uploads"] = @2;
        restart[@"joined_workers"] = @0;
        restart[@"decoded_streams"] = @0;
        NSString *uploads = diagnostics(restart, @"worker_exit_1", NO);
        if (![uploads hasPrefix:@"Additional texture uploads confirmed · 2"] ||
            ![uploads containsString:@"execution_slices  4"] ||
            ![uploads containsString:@"continued_texture_calls  37"] ||
            ![uploads containsString:@"continued_texture_rows  24"] ||
            ![uploads containsString:@"continued_texture_uploads  2"] ||
            [uploads containsString:@"submission decoded"]) return 1;
        restart[@"decoded_streams"] = @3;
        NSString *streams = diagnostics(restart, @"worker_exit_1", NO);
        if (![streams hasPrefix:@"Streams decoded · 3"] || ![streams containsString:@"joined_workers  0"]) return 1;
        restart[@"joined_workers"] = @1;
        NSString *workers = diagnostics(restart, @"worker_exit_1", NO);
        if (![workers hasPrefix:@"Guest workers joined · 1"] || ![workers containsString:@"decoded_streams  3"] ||
            ![workers containsString:@"joined_workers  1"] || ![workers containsString:@"verified  no"] ||
            !expectedLaunchStop(restart, @"worker_exit_1", NO)) return 1;
        restart[@"graphics_submission"] = @"decoded";
        restart[@"graphics_source"] = @"live";
        NSString *submitted = diagnostics(restart, @"worker_exit_1", NO);
        if (![submitted hasPrefix:@"Guest graphics submission decoded"]) return 1;
        for (NSString *reason in @[@"missing_shader_tool_spirv-val", @"untrusted_shader_tool_root",
                                  @"invalid_realtime_shader_index"]) {
            NSString *details = diagnostics(@{@"reason": reason}, @"worker_exit_1", NO);
            NSString *help = [reason hasSuffix:@"index"] ? @"optimized/index.json" : @"PS5_WINDOW_SHADER_TOOLS";
            if (![details containsString:reason] || ![details containsString:help]) return 1;
        }
        NSString *init = diagnostics(@{@"dt_init_returned": @YES, @"constructors_returned": @144}, nil, NO);
        if (![init containsString:@"dt_init_returned  yes"] ||
            ![init containsString:@"constructors_returned  144"]) return 1;
        NSString *entry = diagnostics(@{@"main_entered": @YES, @"main_services": @2}, nil, NO);
        if (![entry containsString:@"main_entered  yes"] ||
            ![entry containsString:@"main_services  2"]) return 1;
        NSString *registration = diagnostics(@{@"reason": @"before_dt_init", @"atexit_returns": @2,
                                                @"callbacks_returned": @0}, nil, NO);
        if (![registration containsString:@"atexit_returns  2"] ||
            ![registration containsString:@"callbacks_returned  0"]) return 1;

        // Reports are synthetic dictionaries. Never infer an interactive
        // result from a worker exit code, submission count or live report.
        NSDictionary *probe = @{@"source": @"generated", @"executed": @NO, @"status": @"pass",
            @"reason": @"probe_complete", @"session": @1, @"submitted": @122, @"completed": @121,
            @"presented": @120, @"dropped": @1, @"errors": @0, @"moved": @YES, @"action": @YES,
            @"released": @YES, @"controller_resume": @YES, @"restarts": @0,
            @"fps": @59.9, @"median_ms": @16.6, @"p95_ms": @17.3, @"p99_ms": @19.7};
        if (!generatedProbePassed(probe)) return 1;
        auto accepts = [&](NSDictionary *changes) {
            NSMutableDictionary *candidate = probe.mutableCopy;
            [candidate addEntriesFromDictionary:changes];
            return generatedProbePassed(candidate);
        };
        if (accepts(@{@"dropped": @99})) {
            fprintf(stderr, "accepted more retired frames than completed frames\n");
            return 1;
        }
        // Two submissions may still be in flight when the probe stops.
        if (!accepts(@{@"submitted": @123}) || accepts(@{@"submitted": @124}) ||
            accepts(@{@"submitted": @121, @"completed": @122}) ||
            accepts(@{@"submitted": @124, @"completed": @124})) return 1;
        if (accepts(@{@"dropped": @(UINT64_MAX)}) ||
            accepts(@{@"submitted": @(UINT64_MAX), @"completed": @(UINT64_MAX),
                      @"presented": @(UINT64_MAX), @"dropped": @1})) return 1;
        if (!accepts(@{@"submitted": @(UINT64_MAX), @"completed": @(UINT64_MAX),
                       @"presented": @(UINT64_MAX - 1), @"dropped": @1})) return 1;

        // NSNumber equality alone considers JSON true equal to 1.
        for (NSString *key in @[@"moved", @"action", @"released", @"controller_resume"])
            if (accepts(@{key: @1})) return 1;
        if (accepts(@{@"executed": @0}) || accepts(@{@"submitted": @122.5}) ||
            accepts(@{@"session": @(0x1p64)}) || accepts(@{@"session": @1.5})) return 1;
        NSData *encoded = [NSJSONSerialization dataWithJSONObject:probe options:0 error:nil];
        if (!encoded || !generatedProbePassed([NSJSONSerialization JSONObjectWithData:encoded
            options:0 error:nil])) return 1;
        for (NSString *key in @[@"submitted", @"completed", @"presented", @"dropped",
                                @"session", @"errors", @"restarts"]) {
            for (id value in @[@YES, @NO, @-1, @0.5, @(NAN), @(INFINITY), @"123", NSNull.null])
                if (accepts(@{key: value})) return 1;
        }
        for (NSString *key in @[@"fps", @"median_ms", @"p95_ms", @"p99_ms"])
            if (accepts(@{key: @YES}) || accepts(@{key: @(INFINITY)})) return 1;

        NSDictionary *invalid = @{@"source": @"live", @"executed": @YES, @"status": @"fail",
            @"reason": @"cancelled", @"session": @0, @"submitted": @119, @"completed": @119,
            @"presented": @119, @"errors": @1, @"moved": @NO, @"action": @NO, @"released": @NO,
            @"dropped": @-1, @"restarts": @-1, @"controller_resume": @NO,
            @"fps": NSNull.null, @"median_ms": @0, @"p95_ms": @-1, @"p99_ms": NSNull.null};
        for (NSString *field in invalid) {
            NSMutableDictionary *bad = probe.mutableCopy;
            bad[field] = invalid[field];
            if (generatedProbePassed(bad)) {
                fprintf(stderr, "accepted invalid generated probe field: %s\n", field.UTF8String);
                return 1;
            }
            [bad removeObjectForKey:field];
            if (generatedProbePassed(bad)) return 1;
        }

        PS5Runner *runner = [PS5Runner new];
        NSString *worker = @(argv[1]), *source = @(argv[2]);
        __block NSString *error;
        __block NSDictionary *report;
        __block BOOL done = NO;
        __block BOOL stopped = NO;
        auto complete = ^(NSDictionary *result, NSString *reason, BOOL stopRequested) {
            stopped = stopRequested;
            if (!NSThread.isMainThread || done) abort();
            error = reason;
            report = result;
            done = YES;
        };
        auto wait = ^{
            NSDate *end = [NSDate dateWithTimeIntervalSinceNow:5];
            while (!done && end.timeIntervalSinceNow > 0)
                [NSRunLoop.mainRunLoop runMode:NSDefaultRunLoopMode beforeDate:end];
            if (!done) abort();
            done = NO;
        };

        auto keyboard = std::make_shared<ps5::macos::GuestKeyboard>();
        if (runner.paused || [runner pause] || [runner resume]) return 1;
        using Channel = ps5::macos::RuntimeChannel;
        __block std::shared_ptr<Channel> runtime;
        auto attach = ^(std::shared_ptr<Channel> channel) {
            if (!NSThread.isMainThread || runtime || !channel) abort();
            runtime = channel;
        };
        [runner run:[source stringByAppendingPathComponent:@"absent"] arguments:@[]
               keyboard:keyboard runtime:attach completion:complete];
        wait();
        if (runtime || ![error isEqual:@"launch_failed"]) return 1;
        for (int launch = 0; launch < 2; ++launch) {
            [runner run:@(argv[0]) arguments:@[@"runtime"] keyboard:keyboard runtime:attach completion:complete];
            if (!runtime) {
                fprintf(stderr, "missing synchronous channel after launch\n");
                return 1;
            }
            keyboard->key(49, true);
            wait();
            if (error || stopped || ![report[@"runtime"] isEqual:@"pass"] || keyboard->sample(0).buttons)
                return 1;
            Channel::Addresses targets{};
            auto capture = runtime->take(targets);
            if (!capture || capture->commands.words != std::vector<uint32_t>{42} ||
                targets != Channel::Addresses{0x2000, 0x3000} || !runtime->retire(1, true)) return 1;
            runtime.reset();
        }

        [runner run:@(argv[0]) arguments:@[@"runtime"] keyboard:nullptr runtime:attach completion:complete];
        if (!runtime) return 1;
        [runner stop];
        if (!runtime->cancelled()) return 1;
        wait();
        if (!stopped) return 1;
        runtime.reset();

        char path[] = "/tmp/ps5-runner-XXXXXX";
        int fd = mkstemp(path);
        if (fd < 0) return 1;
        [runner run:@(argv[0]) arguments:@[@"held", @(path)] keyboard:keyboard completion:complete];
        keyboard->key(49, true);
        bool ready = awaitMarker(fd, 'H');
        unlink(path);
        bool resumed = ready && [runner pause] && [runner resume];
        keyboard->key(49, true);
        keyboard->key(49, false);
        bool tapped = resumed && pwrite(fd, "T", 1, 0) == 1;
        close(fd);
        if (!tapped) [runner stop];
        wait();
        if (!tapped || error || stopped || ![report[@"buttons"] isEqual:@[@0, @0x4000, @0]]) {
            fprintf(stderr, "expected release before fresh Cross tap, got %s\n", report.description.UTF8String ?: "no report");
            return 1;
        }

        [runner run:@(argv[0]) arguments:@[@"resume"] keyboard:keyboard completion:complete];
        keyboard->key(0, true);
        if (![runner pause] || !runner.paused || [runner pause] || keyboard->sample(0).left_x != 128) {
            fprintf(stderr, "pause failed to suspend the worker and release input\n");
            [runner stop];
            wait();
            return 1;
        }
        keyboard->key(49, true);
        if (![runner resume] || runner.paused || [runner resume] || keyboard->sample(0).buttons) return 1;
        keyboard->key(36, true);
        wait();
        if (error || stopped || ![report[@"pad"] isEqual:@"pass"] || runner.paused) return 1;

        [runner run:@(argv[0]) arguments:@[@"resume"] keyboard:keyboard completion:complete];
        if (![runner pause]) return 1;
        [runner stop];
        [runner stop];
        if ([runner resume] || [runner pause] || runner.paused) return 1;
        // The previous slot must stay occupied through child exit and delivery.
        __block BOOL rejected = NO;
        [runner run:@(argv[0]) arguments:@[@"restart"] keyboard:keyboard
            completion:^(NSDictionary *result, NSString *reason, BOOL cancelled) {
                if (result || cancelled || ![reason isEqual:@"busy"]) abort();
                rejected = YES;
            }];
        wait();
        NSDate *end = [NSDate dateWithTimeIntervalSinceNow:2];
        while (!rejected && end.timeIntervalSinceNow > 0)
            [NSRunLoop.mainRunLoop runMode:NSDefaultRunLoopMode beforeDate:end];
        if (!rejected || !stopped || report || ![error isEqual:@"cancelled"]) return 1;

        [runner run:@(argv[0]) arguments:@[@"tap"] keyboard:keyboard completion:complete];
        keyboard->key(0, true);
        keyboard->key(126, true);
        keyboard->key(49, true);
        keyboard->key(49, true, true);
        keyboard->key(49, false);
        keyboard->key(126, false);
        wait();
        if (error || ![report[@"pad"] isEqual:@"pass"] || keyboard->sample(0).left_x != 128) return 1;
        keyboard->key(49, true);
        [runner run:@(argv[0]) arguments:@[@"restart"] keyboard:keyboard completion:complete];
        wait();
        if (error || ![report[@"pad"] isEqual:@"pass"] || keyboard->sample(0).buttons) return 1;

        for (const auto& mode : startupModes) {
            if ([startupDescription(@(mode.launch)) isEqual:@"Run to the selected startup boundary."]) return 1;
#ifdef TEST_LIVE_RUNNER
            if (&mode == &startupModes.front()) {
                for (NSString *path in @[source, [source stringByAppendingPathComponent:@"image.dat"]]) {
                    if (![mode.arguments(path, false) isEqual:@[@"--window", path, @"--auto"]] ||
                        ![mode.arguments(path, true) isEqual:@[path, @"--prepare-session"]]) return 1;
                }
                [runner run:@TEST_LIVE_RUNNER arguments:mode.arguments(source, true) completion:complete];
                wait();
                if (![error isEqual:@"worker_exit_1"] || ![report[@"executed"] isEqual:@NO] ||
                    ![report[@"reason"] isEqual:@"missing_scoped_module"]) return 1;
                continue;
            }
            // Exercise staged choices without qualifying or executing a guest.
            NSString *fixture = [source stringByAppendingPathComponent:@"eboot.bin"];
            [runner run:@TEST_LIVE_RUNNER arguments:mode.arguments(fixture, true) completion:complete];
            wait();
            if (![error isEqual:@"worker_exit_1"] || ![report[@"reason"] isEqual:@"unsupported_source"] ||
                ![report[@"executed"] isEqual:@NO] || ![report[@"dispatch_count"] isEqual:@0] ||
                ![report[@"source_unchanged"] isEqual:@YES]) return 1;
#endif
        }

        NSString *intent = diagnostics(@{@"executed": @YES, @"game_intent_returned": @YES}, nil, NO);
        if (![intent containsString:@"Game-intent initialization returned"]) return 1;
        NSString *user = diagnostics(@{@"executed": @YES, @"video_out_handle": @1,
                                       @"user_service_priority": @700}, nil, NO);
        if (![user containsString:@"User service initialized · priority 700"]) return 1;
        NSString *video = diagnostics(@{@"executed": @YES, @"game_intent_returned": @YES,
                                        @"video_out_handle": @1, @"user_service_priority": NSNull.null}, nil, NO);
        if (![video containsString:@"Virtual video output opened · handle 1"]) return 1;
        NSString *failed = diagnostics(@{@"executed": @YES, @"video_out_handle": NSNull.null}, nil, NO);
        if ([failed containsString:@"video output opened"]) return 1;
        NSDictionary *partial = @{@"executed": @YES, @"reason": @"constructor_fault",
            @"dt_init_entered": @YES, @"dt_init_returned": @NO, @"constructors_returned": @3,
            @"constructor_services": @7, @"guest_pc": @4096, @"source_unchanged": @NO};
        NSString *fault = diagnostics(partial, @"worker_exit_1", YES);
        for (NSString *line in @[@"Entered DT_INIT", @"Constructors returned 3 · services 7",
                                 @"reason  constructor_fault", @"guest_pc  0x1000", @"source_unchanged  no",
                                 @"Stop requested", @"worker_exit_1"])
            if (![fault containsString:line]) return 1;
        if ([fault containsString:@"DT_INIT returned"] || [fault containsString:@"Entered main"]) return 1;
        NSString *mainReport = diagnostics(@{@"executed": @YES, @"main_entered": @YES,
            @"main_services": @0, @"dt_init_entered": @YES, @"dt_init_returned": @YES}, nil, NO);
        if (![mainReport containsString:@"Entered main · services 0"]) return 1;
        NSString *prepared = diagnostics(@{@"executed": @NO, @"reason": @"prepared"}, nil, NO);
        if ([prepared containsString:@"Entered"]) return 1;

        [runner run:[source stringByAppendingPathComponent:@"absent"] arguments:@[] completion:complete];
        wait();
        if (![error isEqual:@"launch_failed"] || report) return 1;

        [runner run:worker arguments:@[@"inspect", [source stringByAppendingPathComponent:@"absent"],
                                       @"--json"] completion:complete];
        wait();
        if (![error isEqual:@"worker_exit_1"] || ![report[@"status"] isEqual:@"fail"]) return 1;

        for (NSString *mode in @[@"qualify", @"report"]) {
            [runner run:@(argv[0]) arguments:@[mode] completion:complete];
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
                // A suspended qualification process must still receive the
                // interruption and preserve its diagnostic after child exit.
                if ([mode isEqual:@"report"] && ![runner pause]) abort();
                [runner stop];
            });
            wait();
            if (!stopped || runner.paused) return 1;
            if ([mode isEqual:@"qualify"]) {
                if (![error isEqual:@"cancelled"] || report) return 1;
            } else {
                if (![error isEqual:@"worker_exit_1"] || ![report[@"reason"] isEqual:@"source_changed"]) return 1;
                NSString *text = diagnostics(report, error, stopped);
                for (NSString *line in @[@"Stop requested", @"reason  source_changed", @"executed  yes",
                                         @"source_unchanged  no", @"dispatch_count  1"])
                    if (![text containsString:line]) return 1;
            }
        }

        [runner run:worker arguments:@[@"inspect", source, @"--json"] completion:complete];
        wait();
        if (stopped || error || ![report[@"status"] isEqual:@"pass"] || ![report[@"executed"] isEqual:@NO]) return 1;

        [runner run:worker arguments:@[@"check", source, @"--json"] completion:complete];
        wait();
        if (error || ![report[@"status"] isEqual:@"blocked"] || ![report[@"executed"] isEqual:@NO]) return 1;

        [runner run:worker arguments:@[@"check", @(argv[3]), @"--json"] completion:complete];
        wait();
        NSString *text = diagnostics(report, error, stopped);
        if (error || [text componentsSeparatedByString:@"fixture_read"].count != 2 ||
            ![text containsString:@"backend_unqualified"]) return 1;

        NSMutableArray *blockers = [NSMutableArray arrayWithObject:@"primary"];
        for (int i = 0; i < 14; ++i) [blockers addObject:[NSString stringWithFormat:@"extra_%d", i]];
        text = diagnostics(@{@"reason": @"primary", @"blockers": blockers}, nil, NO);
        if (![text containsString:@"extra_11"] || [text containsString:@"extra_12"] ||
            ![text containsString:@"2 more blockers"]) return 1;
    }
}
