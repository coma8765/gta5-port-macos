#include "macos/runtime_channel.hpp"

#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace ps5;
using namespace ps5::macos;

static void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

static gpu::SubmissionCapture generated(uint32_t sequence) {
    return {gpu::Origin::generated, 7, sequence, 0x4000, {0x100, {sequence}}, {}, {},
            {{0x2000, {1, 2, uint8_t(sequence)}}}};
}

static void ordering() {
    auto channel = std::make_unique<RuntimeChannel>();
    RuntimeChannel::Addresses addresses{}, targets{0x100000000, 0x200000000};
    check(!channel->take(addresses), "unexpected initial data");
    auto first = generated(1);
    check(channel->publish(first, {}), "first publish failed");
    first.resources.clear();
    check(channel->publish(generated(2), targets), "second publish failed");
    check(!channel->publish(generated(3), {}), "overwrote unread slot");
    check(!channel->retire(1, true), "retired before take");
    check(channel->take(addresses) == generated(1) && !addresses[0], "first snapshot");
    check(channel->take(addresses) == generated(2) && addresses == targets, "second snapshot");
    check(!channel->take(addresses), "duplicate take");
    check(!channel->retire(2, true), "retired out of order");
    check(!channel->publish(generated(3), {}), "take released slot early");
    check(channel->retire(1, false) && !channel->retire(1, true), "duplicate retirement");
    check(channel->publish(generated(3), {}), "slot not reusable");
    check(channel->take(addresses) == generated(3) && !addresses[0], "wrapped snapshot");
    check(channel->retire(2, true) && channel->retire(3, true), "retire wrapped");
    check(channel->submitted() == 3 && channel->retired() == 3 && channel->presented() == 2,
          "incorrect presentation counts");
}

static void reused_submission_payload() {
    auto channel = std::make_unique<RuntimeChannel>();
    const RuntimeChannel::Addresses targets{0x100000000, 0x200000000};
    const auto first = generated(1);
    auto next = first;
    next.sequence = 2;
    check(channel->publish(first, targets) && channel->publish(next, targets),
          "reused command and registration addresses blocked the next sequence");

    RuntimeChannel::Addresses addresses{};
    check(channel->take(addresses) == first && addresses == targets, "lost first receipt");
    check(channel->retire(first.sequence, true), "failed to retire first receipt");
    check(channel->take(addresses) == next && addresses == targets, "reused the first receipt");
    check(!channel->retire(first.sequence, true), "credited the stale receipt to the next sequence");
    check(channel->retire(next.sequence, true) && channel->presented() == 2,
          "the second sequence did not earn its own presentation");
}

static void boundaries() {
    auto skipped = std::make_unique<RuntimeChannel>();
    check(!skipped->publish(generated(2), {}) && skipped->cancelled(), "started after sequence 1");

    auto channel = std::make_unique<RuntimeChannel>();
    auto capture = generated(1);
    auto& payload = capture.resources.front().bytes;
    auto remaining = gpu::max_submission_bytes - gpu::encode_submission(capture).size();
    payload.resize(payload.size() + remaining, 9);
    check(channel->publish(capture, {}), "rejected exact-capacity capture");
    RuntimeChannel::Addresses addresses;
    check(channel->take(addresses) == capture, "truncated exact-capacity capture");
    channel->cancel();
    check(!channel->retire(1, true) && !channel->presented(), "credited cancelled receipt");
}

static void invalid(gpu::SubmissionCapture next) {
    auto channel = std::make_unique<RuntimeChannel>();
    check(channel->publish(generated(1), {}), "initial publish");
    check(!channel->publish(next, {}) && channel->cancelled(), "accepted invalid data");
    RuntimeChannel::Addresses addresses;
    check(!channel->take(addresses) && !channel->publish(generated(2), {}) &&
          channel->submitted() == 1, "continued after cancellation");
}

// Simulate a corrupted wire record without exposing mutable slots in the API.
static void corrupt(uint32_t length) {
    auto channel = std::make_unique<RuntimeChannel>();
    auto capture = generated(1);
    check(channel->publish(capture, {}), "publish for corruption");
    auto bytes = gpu::encode_submission(capture);
    auto storage = std::as_writable_bytes(std::span(channel.get(), 1));
    auto payload = std::as_bytes(std::span(bytes));
    auto start = std::search(storage.begin(), storage.end(), payload.begin(), payload.end());
    check(start != storage.end() && start - storage.begin() >= sizeof(length), "missing payload");
    uint32_t original{};
    std::memcpy(&original, &*start - sizeof(original), sizeof(original));
    check(original == bytes.size(), "unexpected record layout");
    std::memcpy(&*start - sizeof(length), &length, sizeof(length));
    RuntimeChannel::Addresses addresses;
    check(!channel->take(addresses) && channel->cancelled(), "accepted corrupt length");
}

static void processes() {
    char path[] = "/tmp/ps5-runtime-XXXXXX";
    int fd = mkstemp(path);
    check(fd >= 0 && !ftruncate(fd, sizeof(RuntimeChannel)), "file creation");
    auto linked = map_runtime(fd, true);
    check(!unlink(path) && !linked, "accepted linked file");
    check(!ftruncate(fd, 1) && !map_runtime(fd, false), "accepted short file");
    check(!ftruncate(fd, sizeof(RuntimeChannel)), "file resize");
    auto channel = map_runtime(fd, true);
    check(bool(channel), "parent mapping");
    channel->pad.publish({.buttons = 42}, false);
    constexpr unsigned count = 256;
    auto pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        alarm(10);
        channel.reset();
        auto worker = map_runtime(fd, false);
        close(fd);
        PadChannel::Cursor cursor;
        if (!worker || worker->pad.sample(cursor, 1).buttons != 42) _exit(1);
        for (unsigned sequence = 1; sequence <= count; ++sequence) {
            auto capture = generated(sequence);
            while (!worker->publish(capture, {sequence, 2 * sequence})) {
                if (worker->cancelled()) _exit(2);
                std::this_thread::yield();
            }
        }
        while (!worker->cancelled()) std::this_thread::yield();
        _exit(worker->retired() == count && worker->presented() == count / 2 ? 0 : 3);
    }
    close(fd);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (unsigned sequence = 1; sequence <= count; ++sequence) {
        RuntimeChannel::Addresses targets{};
        auto capture = channel->take(targets);
        while (!capture && !channel->cancelled() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
            capture = channel->take(targets);
        }
        check(capture == generated(sequence) && targets == RuntimeChannel::Addresses{sequence, 2 * sequence},
              "cross-process snapshot or registration");
        check(channel->retire(sequence, sequence % 2), "cross-process retirement");
    }
    channel->cancel();
    int status{};
    check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status), "worker");
}

int main() try {
    ordering();
    reused_submission_payload();
    boundaries();
    invalid(generated(1));
    invalid(generated(3));
    auto bad = generated(2);
    bad.queue_id++;
    invalid(bad);
    bad = generated(2);
    bad.resources.front().bytes.resize(gpu::max_submission_bytes);
    invalid(bad);
    corrupt(0);
    corrupt(5);
    corrupt(gpu::max_submission_bytes + 1);
    processes();
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
