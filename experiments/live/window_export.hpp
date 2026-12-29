#pragma once

#include "window_export_process.hpp"
#include <charconv>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <sys/stat.h>

namespace ps5::runtime::live_profile {

struct WindowExportOptions {
    std::filesystem::path worker = LIVE_SHADER_WORKER;
    std::chrono::milliseconds startup_timeout = std::chrono::minutes(1);
    std::chrono::milliseconds reply_timeout = std::chrono::minutes(9);
};

// Only a miss joins preparation. Cache hits never need the socket, mutex or
// future. The renderer still imports and validates every successful reply.
class WindowExport {
    using Path = std::filesystem::path;
    using Clock = std::chrono::steady_clock;
    static long long micros(Clock::duration d) {
        return std::chrono::duration_cast<std::chrono::microseconds>(d).count();
    }

    struct Worker {
        Path workspace;
        WindowExportProcess process;

        ~Worker() {
            process.shutdown();
            // Published exports live alongside this scratch directory and
            // can still be referenced by the store after the session ends.
            std::error_code ignored;
            if (!workspace.empty()) std::filesystem::remove_all(workspace, ignored);
        }
    };

    const Path source, store;
    const bool preparing;
    const WindowExportOptions options;
    std::mutex serial;
    std::stop_source closed, preparing_stop;
    std::future<std::unique_ptr<Worker>> pending;
    std::unique_ptr<Worker> worker;

    static Path private_directory(const Path& directory) {
        struct stat info{};
        if (::lstat(directory.c_str(), &info) || !S_ISDIR(info.st_mode) ||
            info.st_uid != ::geteuid() || (info.st_mode & 0077))
            throw std::runtime_error("invalid_window_shader_workspace");
        return std::filesystem::canonical(directory);
    }

    // The worker stages one bundle next to its eventual publication. A
    // killed process cannot run TemporaryDirectory's cleanup. Reject stale
    // staging before sending so we never claim a previous owner's files.
    static Path staging(const Path& frame, std::error_code& ec) {
        namespace fs = std::filesystem;
        for (fs::directory_iterator it(frame, ec), end; !ec && it != end; it.increment(ec))
            if (it->path().filename().native().starts_with(".compile-")) return it->path();
        return {};
    }

    std::unique_ptr<Worker> start(const Path& requests, std::stop_token stop) const {
        namespace fs = std::filesystem;
        if (stop.stop_requested()) throw std::runtime_error("cancelled");
        const auto begin = Clock::now();
        const auto tools = window_shader_tools(source, std::getenv("METAL_BIN_DIR"), options.worker);
        if (!tools.error.empty()) throw std::runtime_error(tools.error);
        const auto root = private_directory(requests);
        const auto cache = store.empty() ? Path{} : private_directory(store) / "artifacts-v1";
        auto directory = root / "exporter";
        auto next = std::make_unique<Worker>();
        if (::mkdir(directory.c_str(), 0700)) throw std::runtime_error("invalid_window_shader_workspace");
        next->workspace = std::move(directory);
        for (auto name : {"compiler-x86-build", "metal-build", "spirv-tools-build"})
            fs::create_directory_symlink(fs::canonical(tools.root / name), next->workspace / name);
        if (!cache.empty()) {
            for (const auto& path : {root, cache, tools.worker})
                if (path.native().find_first_of("\r\n") != std::string::npos)
                    throw std::runtime_error("invalid_window_shader_config");
            std::ofstream config(next->workspace / "metal-cache.conf");
            config << tools.worker.parent_path().string() << '\n' << cache.string() << '\n' << root.string() << '\n';
            config.close();
            if (!config) throw std::runtime_error("window_shader_config_write_failed");
        }

        if (stop.stop_requested()) throw std::runtime_error("cancelled");
        const auto spawn = Clock::now();
        next->process.start(tools, next->workspace);
        const auto spawned = Clock::now();
        next->process.await_setup(stop, begin + options.startup_timeout);
        std::fprintf(stderr, "RT_EXPORT_STARTUP setup_us=%lld spawn_us=%lld\n",
                     micros(Clock::now() - begin), micros(spawned - spawn));
        return next;
    }

public:
    explicit WindowExport(Path path, bool prepare_shaders = false, Path shader_store = {},
                          WindowExportOptions settings = {})
        : source(std::move(path)), store(std::move(shader_store)), preparing(prepare_shaders),
          options(std::move(settings)) {}
    WindowExport(const WindowExport&) = delete;
    WindowExport& operator=(const WindowExport&) = delete;
    ~WindowExport() { shutdown(); }
    explicit operator bool() const { return !source.empty(); }

    void prewarm(const Path& requests, std::stop_token stop = {}) {
        if (!preparing || !*this) return;
        std::lock_guard lock(serial);
        if (closed.stop_requested() || pending.valid() || worker) return;
        preparing_stop = std::stop_source{};
        pending = std::async(std::launch::async, [this, requests, stop] {
            auto cancel = [this] { preparing_stop.request_stop(); };
            std::stop_callback on_close(closed.get_token(), cancel);
            std::stop_callback on_stop(stop, cancel);
            return start(requests, preparing_stop.get_token());
        });
    }

    void shutdown() noexcept {
        closed.request_stop();
        std::lock_guard lock(serial);
        // Releasing the last async future joins setup and destroys any
        // unused worker without surfacing a failure on cache hits.
        pending = {};
        worker.reset();
    }

    void run(const Path& frame, std::stop_token stop, bool projected = false) {
        namespace fs = std::filesystem;
        std::lock_guard lock(serial);
        std::stop_source active;
        auto cancel = [&] { active.request_stop(); };
        std::stop_callback on_close(closed.get_token(), cancel);
        std::stop_callback on_stop(stop, cancel);
        const auto begin = Clock::now();
        const bool reused = bool(worker);
        if (pending.valid()) {
            std::stop_callback abort_setup(active.get_token(), [this] { preparing_stop.request_stop(); });
            worker = pending.get();
        }
        if (active.stop_requested()) {
            worker.reset();
            throw std::runtime_error("cancelled");
        }
        const auto seq = frame.filename().string();
        uint32_t number{};
        const auto [end, error] = std::from_chars(seq.data(), seq.data() + seq.size(), number);
        const auto requests = projected ? frame.parent_path().parent_path() : frame.parent_path();
        const auto root = worker ? worker->workspace.parent_path() : private_directory(requests);
        const auto expected = (projected ? root / "projected" : root) / seq;
        std::error_code ec;
        if (error != std::errc{} || end != seq.data() + seq.size() || !number || seq.front() == '0' ||
            fs::canonical(frame, ec) != expected || !staging(expected, ec).empty() || ec)
            throw std::runtime_error("invalid_window_shader_frame");

        if (!worker) worker = start(root, active.get_token());
        const auto submitted = Clock::now();
        char status;
        try {
            if (active.stop_requested()) throw std::runtime_error("cancelled");
            worker->process.send_request((projected ? "P" : "F") + seq + "\n");
            status = worker->process.receive(active.get_token(), submitted + options.reply_timeout);
            if (status != 'Y' && status != 'N') throw std::runtime_error("realtime_export_protocol");
        } catch (...) {
            worker.reset();
            if (const auto path = staging(expected, ec); !path.empty()) fs::remove_all(path, ec);
            throw;
        }
        std::fprintf(stderr, "RT_EXPORT_WORKER sequence=%s projected=%d reused=%d setup_wait_us=%lld request_us=%lld ok=%d\n",
                     seq.c_str(), projected, reused, micros(submitted - begin), micros(Clock::now() - submitted),
                     status == 'Y');
        // A refusal leaves the channel synchronized for full-frame fallback.
        if (status == 'N') throw std::runtime_error("realtime_export_refused");
    }
};
}
