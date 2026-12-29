#include "../../experiments/live/window_export.hpp"
#include "../../experiments/gpu/realtime_shader_cache_entries.hpp"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <stdexcept>
#include <string_view>
#include <sys/wait.h>
#include <thread>

using namespace ps5::runtime::live_profile;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {
struct Scratch {
    fs::path path;
    Scratch() {
        auto pattern = (fs::temp_directory_path() / "window-export-XXXXXX").string();
        if (!::mkdtemp(pattern.data())) throw std::runtime_error("mkdtemp");
        path = fs::canonical(pattern);
    }
    ~Scratch() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("window export assertion at line " + std::to_string(line));
}

void expect(std::string_view reason, auto action) {
    try { action(); }
    catch (const std::runtime_error& error) {
        if (reason != error.what()) throw;
        return;
    }
    throw std::logic_error("expected " + std::string(reason));
}

fs::path frame(const fs::path& path, std::string_view action = "ok") {
    fs::create_directories(path);
    std::ofstream(path / "frame.ps5s") << action;
    return path;
}

std::string read(const fs::path& file) {
    std::string line;
    check(bool(std::getline(std::ifstream(file), line)));
    return line;
}

void await(const fs::path& marker) {
    const auto end = std::chrono::steady_clock::now() + 5s;
    while (!fs::exists(marker) && std::chrono::steady_clock::now() < end)
        std::this_thread::sleep_for(5ms);
    check(fs::exists(marker));
}

auto descriptors() {
    return std::distance(fs::directory_iterator("/dev/fd"), fs::directory_iterator{});
}

void install(const fs::path& file) {
    fs::create_directories(file.parent_path());
    std::ofstream(file) << "fixture";
    fs::permissions(file, fs::perms::owner_all);
}
}

int main() {
    Scratch tmp;
    const auto source = tmp.path / "trusted compiler";
    const auto metal = source / "apple-toolchain/mounted/Metal.xctoolchain/usr/metal/current/bin";
    check(::unsetenv("METAL_BIN_DIR") == 0);
    for (auto name : {"compiler-x86-build/first_draw", "metal-build/translate_stage",
                      "spirv-tools-build/tools/spirv-val", "spirv-tools-build/tools/spirv-as",
                      "spirv-tools-build/tools/spirv-dis"}) install(source / name);
    for (auto name : {"metal", "metallib", "metal-nm", "air-validate"}) install(metal / name);

    WindowExportOptions options;
    options.startup_timeout = options.reply_timeout = 5s;
    options.worker = tmp.path / "stub worker.py";
    // No guest tools execute. The fixture speaks the real serial protocol and
    // keeps its latch and observations outside the disposable workspace.
    std::ofstream(options.worker) << R"py(
import os, socket, sys, tempfile, time
from pathlib import Path

work = Path(sys.argv[1])
root = work.parent
assert os.getpgrp() == os.getpid()
assert sys.flags.ignore_environment and sys.flags.no_user_site and sys.dont_write_bytecode
assert work.name == "exporter" and work.stat().st_mode & 0o777 == 0o700
assert (work / "compiler-x86-build/first_draw").is_file()
assert (work / "metal-build/translate_stage").is_file()
assert (work / "spirv-tools-build/tools/spirv-val").is_file()
assert Path.cwd() == Path(tempfile.gettempdir()) == work
assert sys.flags.ignore_environment and sys.flags.no_user_site
assert not (work / "runs").exists()
(root / "metal-bin").write_text(os.environ["METAL_BIN_DIR"])
(root / "pid").write_text(str(os.getpid()))
print("RT_EXPORT_IDENTITY toolchain_sha256=" + "b" * 64, file=sys.stderr, flush=True)
(root / "starting").touch()
while (root / "pause").exists():
    time.sleep(.005)
print("RT_EXPORT_SETUP elapsed_us=123", file=sys.stderr, flush=True)
with socket.socket(fileno=0) as channel:
    for line in channel.makefile("rb"):
        assert line[:1] in (b"P", b"F") and line.endswith(b"\n") and line[1:-1].isdigit()
        directory = root / "projected" if line.startswith(b"P") else root
        target = directory / line[1:-1].decode("ascii")
        action = (target / "frame.ps5s").read_text()
        (target / "request").write_bytes(line)
        if action == "exit":
            sys.exit(1)
        if action == "block":
            (target / ".compile-pending").mkdir()
            (target / "blocked").touch()
            time.sleep(30)
        reply = {"refuse": b"N", "malformed": b"?"}.get(action, b"Y")
        if reply == b"Y":
            (target / "pack").write_text(str(os.getpid()))
        channel.sendall(reply)
)py";

    auto session = [&] { return create_window_shader_requests(tmp.path); };
    const auto store = session();
    const auto requests = session();
    const auto previous = frame(requests / "projected/7");
    const auto baseline = descriptors();
    auto cleaned = [&](const fs::path& root) {
        const auto pid = std::stoi(read(root / "pid"));
        check(pid > 0 && ::waitpid(pid, nullptr, WNOHANG) == -1 && errno == ECHILD);
        check(!fs::exists(root / "exporter"));
        check(descriptors() == baseline);
    };
    {
        WindowExport exporter(source, true, store, options);
        std::ofstream(requests / "pause");
        auto identity = exporter.prewarm(requests);
        await(requests / "starting");
        const auto worker = read(requests / "pid");
        check(read(requests / "metal-bin") == metal.string() && !std::getenv("METAL_BIN_DIR"));
        std::ifstream config(requests / "exporter/metal-cache.conf");
        std::string scripts, cache_dir, owner;
        std::getline(config, scripts);
        std::getline(config, cache_dir);
        std::getline(config, owner);
        config.close();
        check(scripts == options.worker.parent_path() && cache_dir == store / "artifacts-v1" && owner == requests);

        // Only the cold draw joins setup. A complete prepared or resident
        // draw must still resolve while the worker is parked at its latch.
        ps5::gpu::RealtimeShaderCacheEntries cache;
        ps5::gpu::OrderedReplayArtifact draw{};
        draw.draw.sequence = 7;
        check(cache.seed("prepared", ps5::gpu::OrderedReplayArtifact{draw}));
        cache.remember("resident", draw);
        auto resolve = [&](const char* key) {
            if (auto hit = cache.lookup(key)) {
                check(hit->draw.sequence == 7);
                return std::future<void>{};
            }
            return std::async(std::launch::async, [&] { exporter.run(previous, {}, true); });
        };
        auto cold = resolve("cold");
        for (auto key : {"prepared", "resident"}) {
            check(!resolve(key).valid());
            check(!fs::exists(previous / "request"));
        }
        check(cold.valid());
        check(identity.wait_for(1s) == std::future_status::ready && identity.get() == std::string(64, 'b'));
        check(cold.wait_for(20ms) == std::future_status::timeout);
        fs::remove(requests / "pause");
        cold.get();
        check(read(previous / "request") == "P7" && read(previous / "pack") == worker);
        expect("realtime_export_refused", [&] { exporter.run(frame(requests / "8", "refuse"), {}); });
        exporter.run(frame(requests / "7"), {});
        check(read(requests / "7/request") == "F7" && read(requests / "7/pack") == worker);
        expect("invalid_window_shader_frame", [&] { exporter.run(frame(requests / "bad"), {}); });
        expect("invalid_window_shader_frame", [&] { exporter.run(frame(session() / "7"), {}); });
        const auto stale = frame(requests / "9");
        fs::create_directory(stale / ".compile-older");
        expect("invalid_window_shader_frame", [&] { exporter.run(stale, {}); });
        check(fs::exists(stale / ".compile-older"));
        std::ofstream(store / "retained") << (previous / "pack").string();
        exporter.shutdown();
        exporter.shutdown();
        cleaned(requests);
    }

    for (auto [action, reason] : {std::pair{"malformed", "realtime_export_protocol"},
                                  std::pair{"exit", "realtime_export_exited"},
                                  std::pair{"block", "realtime_export_timeout"},
                                  std::pair{"pause", "realtime_export_startup_timeout"}}) {
        const auto root = session();
        auto limits = options;
        if (std::string_view(action) == "pause") {
            std::ofstream(root / "pause");
            limits.startup_timeout = 1s;
        }
        if (std::string_view(action) == "block") limits.reply_timeout = 100ms;
        WindowExport exporter(source, false, {}, limits);
        expect(reason, [&] { exporter.run(frame(root / "7", action), {}); });
        check(!fs::exists(root / "7/.compile-pending"));
        cleaned(root);
    }

    enum class Stop { startup, request, shutdown };
    for (auto stop : {Stop::startup, Stop::request, Stop::shutdown}) {
        const auto root = session();
        WindowExport exporter(source, true, store, options);
        std::stop_source cancel;
        if (stop == Stop::startup) {
            std::ofstream(root / "pause");
            exporter.prewarm(root, cancel.get_token());
        }
        auto blocked = std::async(std::launch::async, [&] {
            exporter.run(frame(root / "7", "block"), stop == Stop::request ? cancel.get_token() : std::stop_token{});
        });
        await(root / (stop == Stop::startup ? "starting" : "7/blocked"));
        if (stop == Stop::shutdown) exporter.shutdown();
        else cancel.request_stop();
        expect("cancelled", [&] { blocked.get(); });
        check(!fs::exists(root / "7/pack") && !fs::exists(root / "7/.compile-pending"));
        cleaned(root);
        if (stop == Stop::request) exporter.run(frame(root / "8"), {});
    }
    const auto restart = session();
    WindowExport(source, true, store, options).run(frame(restart / "7"), {});
    check(read(restart / "7/request") == "F7" && fs::exists(restart / "7/pack"));
    cleaned(restart);
    check(read(read(store / "retained")) == read(requests / "pid"));

    const auto existing = session();
    fs::create_directories(existing / "exporter/runs/retained");
    expect("invalid_window_shader_workspace", [&] {
        WindowExport(source, false, {}, options).run(frame(existing / "7"), {});
    });
    check(fs::is_directory(existing / "exporter/runs/retained"));

    // A session with only cache hits still owns and cancels its setup task.
    const auto cached = session();
    std::ofstream(cached / "pause");
    {
        WindowExport exporter(source, true, store, options);
        exporter.prewarm(cached);
        await(cached / "starting");
        exporter.shutdown();
        expect("cancelled", [&] { exporter.run(previous, {}, true); });
    }
    cleaned(cached);

    // A tool can change between launch configuration and worker startup.
    options.game = tmp.path / "game";
    install(options.game / "file");
    check(window_shader_tools(source, nullptr, options.worker, LIVE_PYTHON, options.game).error.empty());
    const auto compiler = source / "compiler-x86-build/first_draw";
    fs::remove(compiler);
    fs::create_symlink(options.game / "file", compiler);
    expect("untrusted_shader_tool_first_draw", [&] {
        WindowExport(source, false, {}, options).run(frame(session() / "7"), {});
    });
    fs::remove(compiler);
    expect("missing_shader_tool_first_draw", [&] {
        WindowExport(source, false, {}, options).run(frame(session() / "7"), {});
    });
    check(descriptors() == baseline);
}
