#pragma once

#include <chrono>
#include <filesystem>
#include <fstream>
#include <spawn.h>
#include <fcntl.h>
#include <csignal>
#include <cerrno>
#include <stop_token>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char** environ;

namespace ps5::runtime::live_profile {
// A miss is the only time an interactive session needs an external exporter.
// Keep mutable artifacts private to the new request directory. The caller
// still imports and validates the returned pack through the normal GPU API.
class WindowExport {
    std::filesystem::path source, work;

    void prepare(const std::filesystem::path& requests) {
        namespace fs = std::filesystem;
        auto root = fs::canonical(requests);
        auto dir = root / "exporter";
        std::ifstream config(source / "metal-cache.conf");
        std::string tools, seed;
        if (!std::getline(config, tools) || !std::getline(config, seed) ||
            !fs::path(tools).is_absolute() || !fs::path(seed).is_absolute())
            throw std::runtime_error("invalid_window_shader_config");
        auto relative = root.lexically_relative(fs::canonical(seed));
        if (relative.empty() || *relative.begin() != ".." || !fs::create_directory(dir))
            throw std::runtime_error("invalid_window_shader_workspace");
        fs::create_directory(dir / "runs");
        for (auto name : {"inspect_continuation_export.py", "prepare_live_shader_handoff.py",
                          "regenerate_frame_pack.sh"})
            fs::copy_file(source / name, dir / name);
        for (auto name : {"apple-toolchain", "compiler-x86-build", "metal-build", "replay",
                          "spirv-tools-build", "runs/genuine-restored"})
            fs::create_directory_symlink(fs::canonical(source / name), dir / name);
        fs::copy(seed, dir / "artifact-cache", fs::copy_options::recursive | fs::copy_options::copy_symlinks);
        std::ofstream local(dir / "metal-cache.conf");
        local << tools << '\n' << (dir / "artifact-cache").string() << '\n' << root.string() << '\n';
        local.close();
        if (!local) throw std::runtime_error("window_shader_config_write_failed");
        work = std::move(dir);
    }
public:
    explicit WindowExport(std::filesystem::path path) : source(std::move(path)) {}
    explicit operator bool() const { return !source.empty(); }

    void run(const std::filesystem::path& frame, std::stop_token stop, bool projected = false) {
        using namespace std::chrono_literals;
        if (work.empty()) prepare(projected ? frame.parent_path().parent_path() : frame.parent_path());
        if (stop.stop_requested()) throw std::runtime_error("cancelled");
        std::string python = LIVE_PYTHON, flag = "-B";
        auto script = (work / "prepare_live_shader_handoff.py").string();
        auto path = std::filesystem::canonical(frame).string();
        std::string projection = LIVE_PROJECTION_SCRIPT;
        auto workspace = work.string();
        char* args[]{python.data(), flag.data(), projected ? projection.data() : script.data(),
                     projected ? workspace.data() : path.data(), projected ? path.data() : nullptr, nullptr};
        posix_spawnattr_t attr;
        if (posix_spawnattr_init(&attr)) throw std::runtime_error("export_spawn_attributes");
        posix_spawn_file_actions_t io;
        if (posix_spawn_file_actions_init(&io)) {
            posix_spawnattr_destroy(&attr);
            throw std::runtime_error("export_spawn_actions");
        }
        pid_t pid{};
        bool ok = !posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_CLOEXEC_DEFAULT) &&
                  !posix_spawnattr_setpgroup(&attr, 0) &&
                  !posix_spawn_file_actions_addopen(&io, STDIN_FILENO, "/dev/null", O_RDONLY, 0) &&
                  !posix_spawn_file_actions_addopen(&io, STDOUT_FILENO, (frame / "shader-export.log").c_str(),
                                                    O_WRONLY | O_CREAT | O_EXCL, 0600) &&
                  !posix_spawn_file_actions_adddup2(&io, STDOUT_FILENO, STDERR_FILENO) &&
                  !posix_spawn(&pid, python.c_str(), &io, &attr, args, environ);
        posix_spawn_file_actions_destroy(&io);
        posix_spawnattr_destroy(&attr);
        if (!ok) throw std::runtime_error("export_spawn_failed");
        const auto deadline = std::chrono::steady_clock::now() + 9min;
        int status{};
        for (;;) {
            const auto child = waitpid(pid, &status, WNOHANG);
            if (child == pid) break;
            if (child == -1 && errno != EINTR) throw std::runtime_error("export_wait_failed");
            if (stop.stop_requested() || std::chrono::steady_clock::now() >= deadline) {
                kill(-pid, SIGKILL);
                while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
                throw std::runtime_error(stop.stop_requested() ? "cancelled" : "realtime_export_timeout");
            }
            std::this_thread::sleep_for(5ms);
        }
        if (!WIFEXITED(status) || WEXITSTATUS(status))
            throw std::runtime_error("realtime_export_failed");
    }
};
}
