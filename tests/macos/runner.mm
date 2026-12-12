#import "Runner.h"
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

// Simulate qualification. The parent handles interruption cooperatively and
// stays alive until the child exits. A parent-only signal would hang the test.
static int qualify() {
    signal(SIGINT, [](int) {});
    char path[] = "/bin/sleep", seconds[] = "30";
    char *args[] = {path, seconds, nullptr};
    pid_t pid;
    if (posix_spawn(&pid, path, nullptr, nullptr, args, environ)) return 1;
    while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2) return qualify();
    if (argc != 3) return 1;
    @autoreleasepool {
        PS5Runner *runner = [PS5Runner new];
        NSString *worker = @(argv[1]), *source = @(argv[2]);
        __block NSString *error;
        __block NSDictionary *report;
        __block BOOL done = NO;
        auto complete = ^(NSDictionary *result, NSString *reason) {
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

        [runner run:[source stringByAppendingPathComponent:@"absent"] arguments:@[] completion:complete];
        wait();
        if (![error isEqual:@"launch_failed"] || report) return 1;

        [runner run:worker arguments:@[@"inspect", [source stringByAppendingPathComponent:@"absent"],
                                       @"--json"] completion:complete];
        wait();
        if (![error isEqual:@"worker_exit_1"] || ![report[@"status"] isEqual:@"fail"]) return 1;

        [runner run:@(argv[0]) arguments:@[@"qualify"] completion:complete];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
            [runner stop];
        });
        wait();
        if (![error isEqual:@"cancelled"] || report) return 1;

        [runner run:worker arguments:@[@"inspect", source, @"--json"] completion:complete];
        wait();
        if (error || ![report[@"status"] isEqual:@"pass"] || ![report[@"executed"] isEqual:@NO]) return 1;

        [runner run:worker arguments:@[@"check", source, @"--json"] completion:complete];
        wait();
        if (error || ![report[@"status"] isEqual:@"blocked"] || ![report[@"executed"] isEqual:@NO]) return 1;
    }
}
