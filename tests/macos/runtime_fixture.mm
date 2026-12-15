#import <Foundation/Foundation.h>
#include "Scene.hpp"
#include "macos/runtime_worker.hpp"

#include <iostream>
#include <thread>
#include <unistd.h>

namespace {
using namespace ps5;
using namespace ps5::macos;
using namespace std::chrono_literals;

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

enum class Mode { complete, dropped, cancelled };

// Headless protocol test. Retirement acknowledgements are simulated and
// exercise only the worker's handling of receipts. No Metal evidence here.
void exercise(NSURL* executable, Mode mode) {
    std::unique_ptr<FILE, decltype(&fclose)> file(tmpfile(), fclose);
    require(file && !ftruncate(fileno(file.get()), sizeof(RuntimeChannel)), "create channel");
    auto channel = map_runtime(fileno(file.get()), true);
    require(bool(channel), "map channel");

    auto child = [NSTask new];
    child.executableURL = executable;
    child.arguments = @[@"--generated", @"--runtime-stdin"];
    child.standardInput = [[NSFileHandle alloc] initWithFileDescriptor:fileno(file.get()) closeOnDealloc:NO];
    auto output = [NSPipe pipe];
    child.standardOutput = output;
    require([child launchAndReturnError:nil], "launch worker");

    auto deadline = std::chrono::steady_clock::now() + 5s;
    try {
        SceneState expected;
        for (unsigned i = 1; i <= 120; ++i) {
            // Hold back the oldest receipt until the next slot is full. An
            // input posted before retiring i must first affect i + 2.
            const auto peak = std::min(i + 1, 120u);
            while (channel->submitted() < peak && !channel->cancelled() &&
                   std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(1ms);
            require(channel->submitted() == peak, "worker failed to fill both slots");
            RuntimeChannel::Addresses addresses{};
            auto capture = channel->take(addresses);
            require(capture && capture->sequence == i && capture->origin == gpu::Origin::generated,
                    "unexpected capture");
            require(addresses == RuntimeChannel::Addresses{0x200300000, 0}, "wrong generated registration");
            if (i == 3) expected.x += 2;
            expected.action = i == 5;
            auto reference = Scene::capture(expected);
            reference.sequence = i;
            require(*capture == reference, "Pad transition applied to the wrong frame");

            if (mode == Mode::cancelled) {
                channel->cancel();
                break;
            }
            if (i == 1) channel->pad.publish({.left_x = 255}, false);
            if (i == 2 || i == 4) channel->pad.publish({}, false);
            if (i == 3) channel->pad.publish({.buttons = 0x4000}, false);
            require(channel->retire(i, mode == Mode::complete), "receipt failed");
            if (mode == Mode::dropped) break;
        }
        while (child.running && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        require(!child.running, "worker did not exit");
    } catch (...) {
        channel->cancel();
        if (child.running) [child terminate];
        [child waitUntilExit];
        throw;
    }
    [child waitUntilExit];
    NSData* data = [output.fileHandleForReading readDataToEndOfFile];
    NSDictionary* report = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    require([report[@"generated"] isEqual:@YES] && [report[@"executed"] isEqual:@NO], "wrong provenance");
    if (mode == Mode::complete) {
        require(child.terminationStatus == 0 && !channel->cancelled(), "worker failed");
        require([report[@"moved"] isEqual:@YES] && [report[@"action"] isEqual:@YES] &&
                [report[@"released"] isEqual:@YES], "missing input report");
        require([report[@"submitted"] isEqual:@120] && [report[@"presented"] isEqual:@120],
                "wrong receipt counts");
    } else {
        require(child.terminationStatus == 1 && channel->cancelled(), "worker ignored failed receipt");
        require([report[@"submitted"] isEqual:@2] && [report[@"presented"] isEqual:@0],
                "published after cancellation or drop");
    }
}
}

int main(int argc, char** argv) {
    @autoreleasepool {
        if (argc != 2) return 2;
        try {
            for (auto mode : {Mode::dropped, Mode::cancelled, Mode::complete})
                exercise([NSURL fileURLWithPath:@(argv[1])], mode);
        } catch (const std::exception& error) {
            std::cerr << error.what() << '\n';
            return 1;
        }
    }
}
