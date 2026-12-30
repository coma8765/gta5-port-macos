#include "automatic_fixture.hpp"
#include "window_shader_config.hpp"

#include <fstream>
#include <iostream>
#include <thread>

using namespace ps5;
using namespace ps5::runtime::live_profile;
using namespace automatic_fixture;
namespace fs = std::filesystem;

int main(int argc, char** argv) try {
    if (argc != 3) return 2;
    const fs::path root = argv[1];
    const std::string_view mode = argv[2];
    RealtimeOptions options;
    options.shader_library = root / "library";
    options.async_gpu = false;
    if (mode == "external") {
        options.shader_requests = root / mode;
        auto stale = submission(mode);
        ++stale.sequence;
        shader_fixture::write_pack(stale, root / "stale");
    } else if (mode != "prepared") {
        options.shader_store = root / "store";
        options.prepare_shaders = true;
        const bool missing = mode == "missing" || mode == "malformed" || mode == "required" || mode == "offline";
        auto tools = automatic_window_tools(true, true, false, false,
            missing ? nullptr : std::getenv("PS5_WINDOW_SHADER_EXPORTER"), std::getenv("METAL_BIN_DIR"),
            {}, missing ? root / "absent" : fs::path{LIVE_SHADER_ROOT});
        if (missing) options.shader_compiler_error = tools->error;
        else {
            if (!tools->error.empty()) {
                std::cerr << tools->error << '\n';
                return 77;
            }
            options.shader_exporter = tools->root;
            options.shader_requests = root / mode;
        }
    }
    std::stop_source stop;
    std::function<void(std::stop_token)> start;
    auto render = session_renderer(options, &start);
    if (start) start(stop.get_token());
    // Exercise both the worker cancellation path and the explicit external
    // handoff. The latter returns a complete pack for a different sequence.
    std::jthread signal;
    if (mode == "cancel" || mode == "external") {
        signal = std::jthread([&](std::stop_token done) {
            const auto directory = options.shader_requests / "1";
            while (!done.stop_requested() && !fs::exists(directory / "ready"))
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (done.stop_requested()) return;
            if (mode == "cancel") stop.request_stop();
            else {
                for (const auto name : {"export", "pack"})
                    fs::rename(root / "stale" / name, directory / name);
                std::ofstream(directory / "export.ready") << "1\n";
            }
        });
    }
    auto token = mode == "foreign" ? std::stop_source{}.get_token() : stop.get_token();
    bool retired = false;
    const auto completed = render_submission(render, submission(mode), token, [&](const RealtimeCompletion&) {
        if (mode == "writeback") throw std::runtime_error("scoped_write_failed");
        if (retired) throw std::runtime_error("duplicate_flip");
        retired = true;
    });
    if (!retired) throw std::runtime_error("missing_flip");
    std::cout.write(reinterpret_cast<const char*>(completed.rgba.data()), completed.rgba.size());
} catch (const gpu::Error& e) {
    std::cerr << "reason=" << e.reason << '\n';
    return std::string_view(e.reason) == "metal_unavailable" ? 77 : 1;
} catch (const std::exception& e) {
    std::cerr << "reason=" << e.what() << '\n';
    return std::string_view(e.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
