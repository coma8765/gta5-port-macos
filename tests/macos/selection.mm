#import "Runner.h"
#import "SourceSession.h"
#include "StartupModes.hpp"
#include "macos/runtime_channel.hpp"
#include "runtime/module_read.hpp"
#include "runtime/selected_executable.hpp"

#include <csignal>
#include <thread>
#include <unistd.h>

using namespace ps5;
using namespace std::chrono_literals;

static void check(bool ok, const char* why) {
    if (!ok) {
        std::fprintf(stderr, "%s\n", why);
        std::exit(1);
    }
}

// A synthetic process owns a loading thread and the same mapped channel as
// the real worker. Its first publication acknowledges the thread is running.
static int child(const char* path, bool wait) {
    std::signal(SIGINT, SIG_IGN);
    auto channel = macos::map_runtime(STDIN_FILENO, false);
    check(channel && !channel->submitted() && !channel->cancelled(), "stale channel");
    auto expected = runtime::take_selected_executable();
    check(expected.size() == 64 && runtime::take_selected_executable().empty(), "stale identity");
    auto tree = content::open_tree(path);
    auto remaining = runtime::module_read_budget;
    auto file = runtime::read_planned_module(*tree, content::describe(*tree).entry, remaining);
    check(file.has_value(), "missing entry");
    try {
        runtime::verify_selected_executable(*file, expected);
    } catch (const std::runtime_error& error) {
        std::printf(R"({"reason":"%s","pid":%d})", error.what(), getpid());
        return 1;
    }
    std::jthread loader([&] {
        check(channel->publish({gpu::Origin::generated, 1, 1, 0x4000, {0x100, {42}}}, {}), "publish");
        auto end = std::chrono::steady_clock::now() + 4s;
        while (wait && !channel->cancelled()) {
            check(std::chrono::steady_clock::now() < end, "stop missed");
            std::this_thread::sleep_for(1ms);
        }
    });
    loader.join();
    std::printf(R"({"pid":%d,"joined":true,"cancelled":%s})", getpid(),
                channel->cancelled() ? "true" : "false");
    return 0;
}

static void until(bool (^done)()) {
    auto end = [NSDate dateWithTimeIntervalSinceNow:5];
    while (!done()) {
        check(end.timeIntervalSinceNow > 0, "worker timeout");
        [NSRunLoop.mainRunLoop runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
    }
}

int main(int argc, char** argv) {
    if (argc == 4 && std::string_view(argv[3]) == "--runtime-stdin")
        return child(argv[1], std::string_view(argv[2]) == "wait");
    if (argc != 8) return 2;
    @autoreleasepool {
        auto runner = [PS5Runner new];
        auto source = [PS5SourceSession new];
        NSString *worker = @(argv[0]), *probe = @(argv[1]);
        auto folder = [NSURL fileURLWithPath:@(argv[2])];
        auto bad = [NSURL fileURLWithPath:@(argv[3])];
        auto a = [NSURL fileURLWithPath:@(argv[4])], b = [NSURL fileURLWithPath:@(argv[6])];
        NSString *first = @(argv[5]), *second = @(argv[7]);
        check(source.cold && ![source select:nil] && !source.canLaunch && ![first isEqual:second], "picker");
        uint64_t last = 0;
        auto begin = [&] {
            auto id = [source begin];
            check(id > last && [source accepts:id] && ![source begin] && ![source select:a], "overlap");
            check(![source accepts:last] && ![source finish:last inspection:NO report:nil error:nil stopped:YES],
                  "stale completion");
            last = id;
            return id;
        };
        auto inspect = [&](NSURL *url, NSString *digest) {
            check([source select:url] && !source.canLaunch && !source.executable, "reselect");
            auto id = begin();
            __block BOOL done = NO;
            [runner run:probe arguments:@[@"inspect", source.url.path, @"--json"]
                completion:^(NSDictionary *report, NSString *error, BOOL stopped) {
                    auto status = [source finish:id inspection:YES report:report error:error stopped:stopped];
                    if (digest) {
                        check(status && !error && [source.executable isEqual:digest] && source.canLaunch, "inspection");
                        check(![source select:nil] && [source.url isEqual:url], "panel cancel");
                        const auto& mode = startupModes.front();
                        check([mode.arguments(source.url.path, false) isEqual:@[@"--window", url.path, @"--auto"]] &&
                              [mode.arguments(source.url.path, true) isEqual:@[url.path, @"--prepare-session"]],
                              "common session arguments");
                    } else {
                        check(error && !source.url && !source.canLaunch && !source.executable, "invalid input");
                    }
                    done = YES;
                }];
            until(^{ return bool(done); });
        };
        auto launch = [&](bool stop, bool replaced) {
            check(source.canLaunch, "no executable");
            auto id = begin();
            __block BOOL done = NO;
            __block std::shared_ptr<macos::RuntimeChannel> channel;
            [runner run:worker arguments:@[source.url.path, stop ? @"wait" : @"finish"] keyboard:nullptr
                runtime:^(std::shared_ptr<macos::RuntimeChannel> current) { channel = current; }
                selected:source.executable
                completion:^(NSDictionary *report, NSString *error, BOOL stopped) {
                    auto pid = [report[@"pid"] intValue];
                    check(pid > 0 && kill(pid, 0) == -1 && errno == ESRCH, "process still alive");
                    check(stopped == stop && bool(error) == replaced, "worker outcome");
                    if (!replaced) check([report[@"joined"] boolValue] &&
                        [report[@"cancelled"] boolValue] == stop, "join or stop failed");
                    auto status = [source finish:id inspection:NO report:report error:error stopped:stopped];
                    if (replaced) check([status containsString:@"changed"], "entry mismatch ignored");
                    check(source.canLaunch == !(stop || replaced), "restart state");
                    done = YES;
                }];
            check(bool(channel), "worker did not launch");
            if (stop) {
                until(^{ return channel->submitted() == 1; });
                [source stop];
                [runner stop];
                check(channel->cancelled() && [source owns:id] && ![source accepts:id] && ![source select:b],
                      "premature picker");
            }
            std::weak_ptr<macos::RuntimeChannel> old = channel;
            channel.reset();
            until(^{ return bool(done); });
            check(old.expired() && ![source accepts:id], "stale mapping or callback");
        };
        inspect(bad, nil);
#ifdef TEST_LIVE_RUNNER
        // Preparation uses the actual common session, without CPU qualification
        // or guest execution. Both fixtures intentionally omit the guest libc.
        for (NSURL *url in @[folder, a]) for (bool mismatch : {false, true}) {
            inspect(url, first);
            auto id = begin();
            __block BOOL done = NO;
            auto args = startupModes.front().arguments(source.url.path, true);
            [runner run:@TEST_LIVE_RUNNER arguments:args keyboard:nullptr runtime:nil
                selected:mismatch ? second : source.executable
                completion:^(NSDictionary *report, NSString *error, BOOL stopped) {
                    auto reason = mismatch ? @"selected_executable_changed" : @"missing_scoped_module";
                    check([error isEqual:@"worker_exit_1"] && [report[@"executed"] isEqual:@NO] &&
                          [report[@"reason"] isEqual:reason], "common preparation identity");
                    if (!url.hasDirectoryPath)
                        check([report[@"source_unchanged"] isEqual:@YES], "missing package recheck");
                    [source finish:id inspection:NO report:report error:error stopped:stopped];
                    check(!source.url && !source.canLaunch, "failed preparation retained source");
                    done = YES;
                }];
            until(^{ return bool(done); });
        }
#endif
        inspect(folder, first);
        launch(false, false);
        auto closed = [source finish:begin() inspection:NO report:@{@"reason": @"cancelled"}
                               error:nil stopped:NO];
        check(!source.url && [closed containsString:@"Stopped"], "session window close");
        inspect(a, first);
        [source clear];
        check(!source.url && !source.canLaunch, "return to picker");
        inspect(a, first);
        launch(true, false);
        inspect(a, first);
        auto original = [NSData dataWithContentsOfURL:a];
        check([[NSData dataWithContentsOfURL:b] writeToURL:a atomically:YES], "replacement");
        launch(false, true);
        check([original writeToURL:a atomically:YES], "restore");
        for (NSURL *url in @[a, b, a]) {
            inspect(url, url == a ? first : second);
            launch(false, false);
        }
        for (NSString *reason in @[@"cold_compiler_unavailable", @"unsupported_source"]) {
            inspect(a, first);
            auto status = [source finish:begin() inspection:NO report:@{@"reason": reason}
                                   error:@"worker_exit_1" stopped:NO];
            check(!source.url && [status hasPrefix:[reason hasPrefix:@"cold"] ? @"Native" : @"Unsupported"],
                  "failure classification");
        }
        check([source select:a] && [source finish:begin() inspection:YES report:@{
            @"status": @"pass", @"track": @"inspect", @"executed": @NO, @"executable_sha256": @"bad"}
            error:nil stopped:NO] && !source.canLaunch, "unverified source");
    }
    return 0;
}
