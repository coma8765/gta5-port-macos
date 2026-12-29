#pragma once

#include "window_shader_config.hpp"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <optional>
#include <poll.h>
#include <spawn.h>
#include <stop_token>
#include <string_view>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern char** environ;

namespace ps5::runtime::live_profile {

// One serial owner. The worker moves its stdin socket to a non-inheritable
// descriptor. Its compiler children remain in the same process group.
class WindowExportProcess {
    pid_t pid{-1};
    int channel{-1}, setup{-1};

    std::optional<char> read_available() const {
        char bytes[2];
        ssize_t count;
        do { count = ::recv(channel, bytes, sizeof(bytes), MSG_DONTWAIT); }
        while (count < 0 && errno == EINTR);
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return {};
        if (count <= 0) throw std::runtime_error("realtime_export_exited");
        if (count != 1) throw std::runtime_error("realtime_export_protocol");
        return bytes[0];
    }

    void wait_readable(std::stop_token stop, std::chrono::steady_clock::time_point deadline,
                       const char* timeout_error) const {
        using namespace std::chrono;
        // A compiler child can still hold stderr after the worker exits.
        // Watch the private socket for EOF even while waiting for setup.
        pollfd io[]{{channel, POLLIN, 0}, {setup, POLLIN, 0}};
        for (;;) {
            if (stop.stop_requested()) throw std::runtime_error("cancelled");
            const auto remaining = ceil<milliseconds>(deadline - steady_clock::now());
            if (remaining <= 0ms) throw std::runtime_error(timeout_error);
            const auto ready = ::poll(io, 2, static_cast<int>(std::min(20ms, remaining).count()));
            if (!ready || (ready < 0 && errno == EINTR)) continue;
            if (ready < 0) throw std::runtime_error("export_poll_failed");
            if (stop.stop_requested()) throw std::runtime_error("cancelled");
            if (setup < 0) return;
            if (io[0].revents && read_available()) throw std::runtime_error("realtime_export_protocol");
            if (io[1].revents) return;
        }
    }

public:
    WindowExportProcess() = default;
    WindowExportProcess(const WindowExportProcess&) = delete;
    WindowExportProcess& operator=(const WindowExportProcess&) = delete;
    ~WindowExportProcess() { shutdown(); }

    void shutdown() noexcept {
        if (setup != -1) ::close(setup);
        setup = -1;
        if (channel != -1) ::close(channel);
        channel = -1;
        if (pid > 0) {
            ::kill(-pid, SIGKILL);
            while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
            pid = -1;
        }
    }

    void start(const WindowShaderTools& tools, const std::filesystem::path& workspace) {
        if (pid > 0) throw std::logic_error("export_already_started");
        auto python = tools.python.string(), worker = tools.worker.string(), work = workspace.string();
        char ignore_env[] = "-E", no_user_site[] = "-s", no_bytecode[] = "-B";
        char* args[]{python.data(), ignore_env, no_user_site, no_bytecode, worker.data(), work.data(), nullptr};
        // Include nested compiler temporaries in the session's cleanup even
        // when cancellation prevents the Python context managers from running.
        std::string metal = "METAL_BIN_DIR=" + tools.metal.string(), scratch = "TMPDIR=" + work;
        std::vector<char*> env;
        for (auto** item = environ; *item; ++item) {
            const std::string_view variable(*item);
            if (!variable.starts_with("METAL_BIN_DIR=") && !variable.starts_with("TMPDIR=")) env.push_back(*item);
        }
        env.push_back(metal.data());
        env.push_back(scratch.data());
        env.push_back(nullptr);

        posix_spawnattr_t attr;
        if (posix_spawnattr_init(&attr)) throw std::runtime_error("export_spawn_attributes");
        posix_spawn_file_actions_t io;
        if (posix_spawn_file_actions_init(&io)) {
            posix_spawnattr_destroy(&attr);
            throw std::runtime_error("export_spawn_actions");
        }
        int pair[2]{-1, -1}, diagnostics[2]{-1, -1};
        int on = 1;
        pid_t child{};
        const bool ok = !socketpair(AF_UNIX, SOCK_STREAM, 0, pair) && !pipe(diagnostics) &&
            !setsockopt(pair[0], SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on)) &&
            !fcntl(pair[0], F_SETFD, FD_CLOEXEC) && !fcntl(pair[1], F_SETFD, FD_CLOEXEC) &&
            !fcntl(diagnostics[0], F_SETFD, FD_CLOEXEC) && !fcntl(diagnostics[1], F_SETFD, FD_CLOEXEC) &&
            !posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_CLOEXEC_DEFAULT) &&
            !posix_spawnattr_setpgroup(&attr, 0) &&
#if __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ >= 260000
            !posix_spawn_file_actions_addchdir(&io, work.c_str()) &&
#else
            !posix_spawn_file_actions_addchdir_np(&io, work.c_str()) &&
#endif
            !posix_spawn_file_actions_adddup2(&io, pair[1], STDIN_FILENO) &&
            !posix_spawn_file_actions_adddup2(&io, diagnostics[1], STDOUT_FILENO) &&
            !posix_spawn_file_actions_adddup2(&io, STDOUT_FILENO, STDERR_FILENO) &&
            !posix_spawn(&child, python.c_str(), &io, &attr, args, env.data());
        posix_spawn_file_actions_destroy(&io);
        posix_spawnattr_destroy(&attr);
        if (pair[1] >= 0) ::close(pair[1]);
        if (diagnostics[1] >= 0) ::close(diagnostics[1]);
        if (!ok) {
            if (pair[0] >= 0) ::close(pair[0]);
            if (diagnostics[0] >= 0) ::close(diagnostics[0]);
            throw std::runtime_error("export_spawn_failed");
        }
        channel = pair[0];
        setup = diagnostics[0];
        pid = child;
    }

    // The worker identifies the toolchain before compiling headers.
    // Either line can arrive fragmented, or both in the same pipe read.
    std::string await_setup(std::stop_token stop, std::chrono::steady_clock::time_point deadline,
                            auto&& identified) {
        std::string buffer, pin;
        while (buffer.size() < 512) {
            wait_readable(stop, deadline, "realtime_export_startup_timeout");
            char data[512];
            const auto count = ::read(setup, data, sizeof data - buffer.size());
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) throw std::runtime_error("realtime_export_exited");
            buffer.append(data, count);
            if (pin.empty()) {
                constexpr std::string_view prefix = "RT_EXPORT_IDENTITY toolchain_sha256=";
                const auto end = buffer.find('\n');
                if (end == buffer.npos) continue;
                if (!buffer.starts_with(prefix) || end != prefix.size() + 64) break;
                pin = buffer.substr(prefix.size(), 64);
                if (pin.find_first_not_of("0123456789abcdef") != pin.npos) break;
                identified(pin);
                buffer.erase(0, end + 1);
            }
            if (buffer.find('\n') == buffer.npos) continue;
            constexpr std::string_view prefix = "RT_EXPORT_SETUP elapsed_us=";
            if (!buffer.starts_with(prefix) || buffer.size() <= prefix.size() + 1 ||
                buffer.find_first_not_of("0123456789", prefix.size()) != buffer.size() - 1) break;
            ::close(setup);
            setup = -1;
            return pin;
        }
        throw std::runtime_error("realtime_export_protocol");
    }

    void send_request(const std::string& line) const {
        // A late byte from the previous request cannot acknowledge this one.
        if (read_available()) throw std::runtime_error("realtime_export_protocol");
        ssize_t sent;
        do { sent = ::send(channel, line.data(), line.size(), MSG_DONTWAIT); }
        while (sent < 0 && errno == EINTR);
        if (sent < 0 && (errno == EPIPE || errno == ECONNRESET || errno == ENOTCONN))
            throw std::runtime_error("realtime_export_exited");
        if (sent != static_cast<ssize_t>(line.size())) throw std::runtime_error("export_send_failed");
    }

    char receive(std::stop_token stop, std::chrono::steady_clock::time_point deadline) const {
        for (;;) {
            wait_readable(stop, deadline, "realtime_export_timeout");
            if (auto status = read_available()) return *status;
        }
    }
};
}
