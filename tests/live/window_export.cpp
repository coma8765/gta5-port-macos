#include "../../experiments/live/window_export.hpp"
#include <thread>

using ps5::runtime::live_profile::WindowExport;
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

void check(bool ok) {
    if (!ok) throw std::runtime_error("window export wiring");
}
}

int main() {
    Scratch tmp;
    const auto source = tmp.path / "pinned exporter";
    const auto store = tmp.path / "shader store";
    fs::create_directory(store);
    for (auto name : {"apple-toolchain", "compiler-x86-build", "metal-build", "spirv-tools-build",
                      "runs/genuine-restored", "replay/tools/anyps5", "old cache"})
        fs::create_directories(source / name);
    // Tiny handoff fixtures exercise the live and projection process boundaries
    // without a guest, compiler or Metal device.
    std::ofstream(source / "prepare_live_shader_handoff.py") << R"py(
import os, sys, pathlib, time
frame = pathlib.Path(sys.argv[1])
print("request", frame.name)
(frame / "pid").write_text(str(os.getpid()))
if frame.name == "8":
    raise ValueError("test export failure")
if frame.name == "10":
    time.sleep(30)
(frame / "pack").mkdir()
)py";
    std::ofstream(source / "inspect_continuation_export.py") <<
        "def inspect_capture(path): return dict(origin=2, sequence=7, capture_sha256='abc'), {}\n"
        "def inspect_export(bundle, previous): return dict(capture_sha256='abc', draw_count=1, translated_pairs=1)\n";
    std::ofstream(source / "regenerate_frame_pack.sh") << R"sh(set -eu
cd "$(dirname "$0")"
test "$(dirname "$(dirname "$1")")" = "$(sed -n '3p' metal-cache.conf)"
mkdir -p "runs/$2/export" "runs/$2/pack"
: > "runs/$2/storage-proof-candidates.txt"
)sh";
    const auto tools = fs::canonical(LIVE_PROJECTION_SCRIPT).parent_path();
    for (bool projected : {true, false}) {
        const auto requests = tmp.path / (projected ? "projection" : "full");
        const auto frame = (projected ? requests / "projected" : requests) / "7";
        fs::create_directories(frame);
        std::ofstream(frame / "frame.ps5s") << "fixture";
        WindowExport exporter(source, true, projected ? store : fs::path{});
        exporter.run(frame, {}, projected);
        const auto dir = requests / "exporter";
        std::ifstream config(dir / "metal-cache.conf");
        std::string generator, cache, owner;
        std::getline(config, generator);
        std::getline(config, cache);
        std::getline(config, owner);
        check(generator == tools.string() && owner == requests.string());
        check(cache == (projected ? store / "artifacts-v1" : dir / "artifact-cache").string());
        check(fs::equivalent(dir / "replay/tools/anyps5", tools) && fs::is_directory(frame / "pack"));
    }
    {
        const auto requests = tmp.path / "reused";
        WindowExport exporter(source, true);
        auto submit = [&](int sequence, bool projected = false, std::stop_token token = {}) {
            auto frame = (projected ? requests / "projected" : requests) / std::to_string(sequence);
            fs::create_directories(frame);
            std::ofstream(frame / "frame.ps5s") << "fixture";
            exporter.run(frame, token, projected);
        };
        auto log = [&](const fs::path& frame) {
            std::ifstream input(requests / frame / "shader-export.log");
            return std::string(std::istreambuf_iterator<char>(input), {});
        };
        auto pid = [&](int sequence) {
            pid_t value{};
            std::ifstream(requests / std::to_string(sequence) / "pid") >> value;
            check(value > 0);
            return value;
        };
        submit(7, true);
        try { submit(8); check(false); }
        catch (const std::runtime_error& e) { check(std::string_view(e.what()) == "realtime_export_failed"); }
        submit(9);
        const auto worker = pid(9);
        check(pid(8) == worker && log("projected/7").find("pid=" + std::to_string(worker)) != std::string::npos);
        check(log("8").find("test export failure") != std::string::npos);
        check(log("9").find("request 9") != std::string::npos && log("9").find("failure") == std::string::npos);
        check(fs::exists(requests / "9/pack"));
        // A second publication must fail without replacing an existing log.
        auto previous = log("9");
        try { submit(9); check(false); }
        catch (const std::runtime_error& e) { check(std::string_view(e.what()) == "realtime_export_failed"); }
        check(log("9") == previous);
        std::stop_source cancel;
        std::jthread stopper([&] {
            using namespace std::chrono_literals;
            for (int i = 0; i < 500 && !fs::exists(requests / "10/pid"); ++i) std::this_thread::sleep_for(10ms);
            cancel.request_stop();
        });
        try { submit(10, false, cancel.get_token()); check(false); }
        catch (const std::runtime_error& e) { check(std::string_view(e.what()) == "cancelled"); }
        check(pid(10) == worker && !fs::exists(requests / "10/pack"));
        check(::waitpid(worker, nullptr, WNOHANG) == -1 && errno == ECHILD);
        submit(11);
        check(pid(11) != worker && fs::exists(requests / "11/pack"));
    }
    std::ofstream(source / "metal-cache.conf") << (source / "replay/tools/anyps5").string()
                                             << '\n' << (source / "old cache").string() << '\n';
    std::ofstream(source / "old cache/seed") << "legacy";
    const auto legacy = tmp.path / "legacy";
    fs::create_directories(legacy / "7");
    WindowExport(source).run(legacy / "7", {});
    check(fs::equivalent(legacy / "exporter/replay", source / "replay"));
    check(fs::is_regular_file(legacy / "exporter/artifact-cache/seed"));
}
