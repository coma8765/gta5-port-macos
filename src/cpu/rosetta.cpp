#include <signal.h>
#include "rosetta.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <poll.h>
#include <spawn.h>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>

namespace ps5::cpu::rosetta {
#ifdef PS5_TEST_DEADLINE_POLLS
thread_local unsigned corrupt_reply{}, last_requests{}, last_hits{};
#endif
namespace {
using Clock = std::chrono::steady_clock;

bool exchange(int fd, bool send, void* bytes, size_t length, Clock::time_point deadline) {
    auto* p = static_cast<uint8_t*>(bytes);
    while (length) {
        auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        if (left.count() <= 0) return false;
        auto n = send ? write(fd, p, length) : read(fd, p, length);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) {
            pollfd event{fd, short(send ? POLLOUT : POLLIN), 0};
            if (poll(&event, 1, int(left.count())) < 0 && errno != EINTR) return false;
            continue;
        }
        if (n <= 0) return false;
        length -= n;
        p += n;
    }
    return true;
}

bool launch(int socket, pid_t& pid) {
    char path[PATH_MAX], resolved[PATH_MAX];
    uint32_t size = sizeof path;
    if (_NSGetExecutablePath(path, &size) || !realpath(path, resolved)) return false;
    std::string helper(resolved);
    helper.resize(helper.rfind('/') + 1);
    helper += "ps5_rosetta_helper";
    char* argv[]{helper.data(), nullptr};
    char* env[]{nullptr};
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    if (posix_spawn_file_actions_init(&actions)) return false;
    bool ok = false;
    if (!posix_spawnattr_init(&attr)) {
        pid_t child;
        ok = !posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT) &&
             !posix_spawn_file_actions_adddup2(&actions, socket, STDIN_FILENO) &&
             !posix_spawn(&child, argv[0], &actions, &attr, argv, env);
        if (ok) pid = child;
        posix_spawnattr_destroy(&attr);
    }
    posix_spawn_file_actions_destroy(&actions);
    return ok;
}
}

Worker::Worker(Backend selected) : backend(selected) {
    if (native()) return;
    int pair[2], one = 1;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) throw std::runtime_error("rosetta_socket");
    fd = pair[0];
    bool ok = !setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one) &&
              !fcntl(fd, F_SETFL, O_NONBLOCK) && launch(pair[1], pid);
    close(pair[1]);
    Header ready{};
    if (!ok || !exchange(fd, false, &ready, sizeof ready, Clock::now() + std::chrono::seconds(3)) ||
        ready != request) {
        close_worker();
        throw std::runtime_error("rosetta_helper_unavailable");
    }
}

void Worker::close_worker() {
    if (fd >= 0) close(fd);
    fd = -1;
    if (pid > 0) {
        kill(pid, SIGKILL);
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
        pid = -1;
    }
}

Worker::~Worker() {
    close_worker();
#ifdef PS5_TEST_DEADLINE_POLLS
    last_requests = request.sequence;
    last_hits = hits;
#endif
    if (native()) {
        std::fprintf(stderr, "arm64_batches=1 arm64_misses=%u arm64_hits=%llu arm64_blocks=%llu "
                     "arm64_bytes=%llu arm64_instructions=%llu\n",
                     request.sequence, hits, batches, iterations, instructions);
        return;
    }
    std::fprintf(stderr, "rosetta_translated=1 rosetta_requests=%u rosetta_hits=%llu rosetta_blocks=%llu "
                 "rosetta_bytes=%llu rosetta_instructions=%llu rosetta_failures=%llu\n",
                 request.sequence, hits, batches, iterations, instructions, failures);
}

bool Worker::cached(bool update, uint32_t index, std::span<const uint8_t> input,
                    std::span<const uint8_t> old) {
    if ((!native() && fd < 0) || input.empty() || (update && old.size() != input.size())) return false;
    // Several versions of the same range may coexist. A hit must cover the
    // entire requested slice, never truncate it to fit a stale short reply.
    for (unsigned step = 0; step < slots; ++step) {
        unsigned slot = (active + step) % slots;
        auto& key = keys[slot];
        auto offset = index - key.first;
        if (update != key.update || offset >= key.count || input.size() > key.count - offset)
            continue;
        const auto& reply = replies[slot];
        if (memcmp(input.data(), reply.source.data() + offset, input.size()) ||
            (update && memcmp(old.data(), reply.previous.data() + offset, old.size()))) continue;
        key.used = ++accesses;
        active = slot;
        ++hits;
        return true;
    }
    return false;
}

bool Worker::compute(bool update, uint32_t index, std::span<const uint8_t> input,
                     std::span<const uint8_t> old) {
    if ((!native() && fd < 0) || input.empty() || input.size() > capacity ||
        (update && old.size() != input.size())) return false;
    // Evict only on miss. Publish the new key after validating the full reply.
    auto victim = std::ranges::min_element(keys, {}, &Key::used);
    active = unsigned(victim - keys.begin());
    *victim = {};
    auto& [source, previous, values, changes] = replies[active];
    request.count = uint32_t(input.size());
    request.update = update;
    ++request.sequence;
    memcpy(source.data(), input.data(), input.size());
    if (update) memcpy(previous.data(), old.data(), old.size());
    if (native()) {
        // Fixed-width arithmetic on owned snapshots only. Clang vectorizes
        // the two independent passes on arm64. Change flags must be 0 or 1.
        for (size_t i = 0; i < input.size(); ++i)
            values[i] = uint8_t(~source[i]);
        if (update)
            for (size_t i = 0; i < input.size(); ++i)
                changes[i] = previous[i] != values[i];
        *victim = {index, request.count, update, ++accesses};
        return true;
    }
    auto deadline = Clock::now() + std::chrono::milliseconds(100);
    Header reply{};
    bool ok = exchange(fd, true, &request, sizeof request, deadline) &&
              exchange(fd, true, source.data(), input.size(), deadline) &&
              (!update || exchange(fd, true, previous.data(), old.size(), deadline)) &&
              exchange(fd, false, &reply, sizeof reply, deadline) && reply == request &&
              exchange(fd, false, values.data(), input.size(), deadline) &&
              (!update || exchange(fd, false, changes.data(), old.size(), deadline));
#ifdef PS5_TEST_DEADLINE_POLLS
    if (ok && corrupt_reply == 1) values[request.count - 1] ^= 1;
    if (ok && corrupt_reply == 2) changes[request.count - 1] ^= 1;
#endif
    // Validate all returned data before exposing even the first iteration.
    if (ok) {
        unsigned mismatch{};
        for (unsigned i = 0; i < request.count; ++i) {
            mismatch |= (values[i] ^ source[i]) ^ 255;
            if (update) mismatch |= changes[i] ^ (previous[i] != values[i]);
        }
        ok = !mismatch;
    }
    if (!ok) {
        ++failures;
        close_worker();
    } else {
        *victim = {index, request.count, update, ++accesses};
    }
    return ok;
}
}
