#pragma once

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <spawn.h>
#include <fcntl.h>
#include <csignal>
#include <cerrno>
#include <stop_token>
#include <sys/wait.h>
#include <cstdio>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

extern char** environ;

namespace ps5::runtime::live_profile {
// A miss is the only time an interactive session needs an external exporter.
// Keep handoff files private to the request directory. Only verified compiler
// artifacts can be shared via the configured private shader store. The caller
// still imports and validates the returned pack through the normal GPU API.
class WindowExport {
    std::filesystem::path source, work, store;
    bool preparing;

    void prepare(const std::filesystem::path& requests) {
        namespace fs = std::filesystem;
        auto root = fs::canonical(requests);
        auto dir = root / "exporter";
        fs::path tools, cache = dir / "artifact-cache";
        std::string seed;
        if (preparing) {
            // The historical exporter ships an older absolute-vertex lowering.
            // Use the same current generator and checker on hits and cold fallback.
            tools = fs::canonical(LIVE_PROJECTION_SCRIPT).parent_path();
            if (!store.empty()) cache = fs::canonical(store) / "artifacts-v1";
        } else {
            std::ifstream config(source / "metal-cache.conf");
            std::string legacy;
            if (!std::getline(config, legacy) || !std::getline(config, seed) ||
                !fs::path(legacy).is_absolute() || !fs::path(seed).is_absolute())
                throw std::runtime_error("invalid_window_shader_config");
            tools = legacy;
            auto relative = root.lexically_relative(fs::canonical(seed));
            if (relative.empty() || *relative.begin() != "..")
                throw std::runtime_error("invalid_window_shader_workspace");
        }
        for (const auto& path : {tools, cache, root})
            if (path.string().find_first_of("\r\n") != std::string::npos)
                throw std::runtime_error("invalid_window_shader_config");
        if (!fs::create_directory(dir))
            throw std::runtime_error("invalid_window_shader_workspace");
        fs::create_directory(dir / "runs");
        for (auto name : {"inspect_continuation_export.py", "prepare_live_shader_handoff.py",
                          "regenerate_frame_pack.sh"})
            fs::copy_file(source / name, dir / name);
        for (auto name : {"compiler-x86-build", "metal-build", "spirv-tools-build", "runs/genuine-restored"})
            fs::create_directory_symlink(fs::canonical(source / name), dir / name);
        if (const char* metal = std::getenv("METAL_BIN_DIR"); !metal || !*metal)
            fs::create_directory_symlink(fs::canonical(source / "apple-toolchain"), dir / "apple-toolchain");
        if (preparing) {
            fs::create_directories(dir / "replay/tools");
            fs::create_directory_symlink(tools, dir / "replay/tools/anyps5");
        } else {
            fs::create_directory_symlink(fs::canonical(source / "replay"), dir / "replay");
            fs::copy(seed, cache, fs::copy_options::recursive | fs::copy_options::copy_symlinks);
        }
        std::ofstream local(dir / "metal-cache.conf");
        local << tools.string() << '\n' << cache.string() << '\n' << root.string() << '\n';
        local.close();
        if (!local) throw std::runtime_error("window_shader_config_write_failed");
        work = std::move(dir);
    }
    // One serialized request at a time. Only the worker's stdin inherits the
    // child socket; the helper moves it to a non-inheritable descriptor.
    pid_t pid{-1};
    int channel{-1};

    void shutdown_worker() noexcept {
        if (channel != -1) ::close(channel);
        channel = -1;
        if (pid > 0) {
            ::kill(-pid, SIGKILL);
            while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
        }
        pid = -1;
    }

    void start() {
        std::string python = LIVE_PYTHON, flag = "-B";
        auto script = (std::filesystem::path(LIVE_PROJECTION_SCRIPT).parent_path() /
                       "live_export_worker.py").string();
        auto workspace = work.string();
        char* args[]{python.data(), flag.data(), script.data(), workspace.data(), nullptr};
        posix_spawnattr_t attr;
        if (posix_spawnattr_init(&attr)) throw std::runtime_error("export_spawn_attributes");
        posix_spawn_file_actions_t io;
        if (posix_spawn_file_actions_init(&io)) {
            posix_spawnattr_destroy(&attr);
            throw std::runtime_error("export_spawn_actions");
        }
        int pair[2]{-1, -1};
        int on = 1;
        pid_t child{};
        bool ok = !socketpair(AF_UNIX, SOCK_STREAM, 0, pair) &&
                  !setsockopt(pair[0], SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on)) &&
                  !fcntl(pair[0], F_SETFD, FD_CLOEXEC) &&
                  !posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_CLOEXEC_DEFAULT) &&
                  !posix_spawnattr_setpgroup(&attr, 0) &&
                  !posix_spawn_file_actions_adddup2(&io, pair[1], STDIN_FILENO) &&
                  !posix_spawn_file_actions_addopen(&io, STDOUT_FILENO, "/dev/null", O_WRONLY, 0) &&
                  !posix_spawn_file_actions_adddup2(&io, STDOUT_FILENO, STDERR_FILENO) &&
                  !posix_spawn(&child, python.c_str(), &io, &attr, args, environ);
        posix_spawn_file_actions_destroy(&io);
        posix_spawnattr_destroy(&attr);
        if (pair[1] >= 0) ::close(pair[1]);
        if (!ok) {
            if (pair[0] >= 0) ::close(pair[0]);
            throw std::runtime_error("export_spawn_failed");
        }
        channel = pair[0];
        pid = child;
    }

    bool request(const std::string& message, std::stop_token stop) {
        using namespace std::chrono_literals;
        const auto deadline = std::chrono::steady_clock::now() + 9min;
        if (::send(channel, message.data(), message.size(), MSG_DONTWAIT) !=
            static_cast<ssize_t>(message.size())) throw std::runtime_error("export_send_failed");
        pollfd io{channel, POLLIN, 0};
        for (;;) {
            if (stop.stop_requested()) throw std::runtime_error("cancelled");
            if (std::chrono::steady_clock::now() >= deadline)
                throw std::runtime_error("realtime_export_timeout");
            const auto ready = ::poll(&io, 1, 20);
            if (ready == 0 || (ready < 0 && errno == EINTR)) continue;
            char status{};
            if (ready < 0 || ::recv(channel, &status, 1, MSG_DONTWAIT) != 1 ||
                (status != 'Y' && status != 'N'))
                throw std::runtime_error("realtime_export_failed");
            return status == 'Y';
        }
    }
public:
    explicit WindowExport(std::filesystem::path path, bool prepare_shaders = false,
                          std::filesystem::path shader_store = {})
        : source(std::move(path)), store(std::move(shader_store)), preparing(prepare_shaders) {}
    WindowExport(const WindowExport&) = delete;
    WindowExport& operator=(const WindowExport&) = delete;
    ~WindowExport() { shutdown_worker(); }
    explicit operator bool() const { return !source.empty(); }

    void run(const std::filesystem::path& frame, std::stop_token stop, bool projected = false) {
        using namespace std::chrono;
        if (stop.stop_requested()) throw std::runtime_error("cancelled");
        if (work.empty()) prepare(projected ? frame.parent_path().parent_path() : frame.parent_path());
        auto seq = frame.filename().string();
        auto root = work.parent_path();
        if (projected) root /= "projected";
        if (seq.empty() || seq.size() > 20 || seq.find_first_not_of("0123456789") != seq.npos ||
            std::filesystem::canonical(frame) != root / seq)
            throw std::runtime_error("invalid_window_shader_frame");
        const auto begin = steady_clock::now();
        const bool reused = pid > 0;
        if (!reused) start();
        const auto submitted = steady_clock::now();
        bool ok{};
        try {
            ok = request((projected ? "P" : "F") + seq + "\n", stop);
        } catch (...) {
            shutdown_worker();
            throw;
        }
        const auto done = steady_clock::now();
        std::fprintf(stderr, "RT_EXPORT_WORKER sequence=%s projected=%d reused=%d spawn_us=%lld request_us=%lld ok=%d\n",
                     seq.c_str(), projected, reused,
                     static_cast<long long>(duration_cast<microseconds>(submitted - begin).count()),
                     static_cast<long long>(duration_cast<microseconds>(done - submitted).count()), ok);
        if (!ok) throw std::runtime_error("realtime_export_failed");
    }
};
}
