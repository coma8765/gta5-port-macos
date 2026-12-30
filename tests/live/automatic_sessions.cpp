#include "automatic_fixture.hpp"
#include "window_shader_config.hpp"

#include <cerrno>
#include <chrono>
#include <iostream>
#include <sys/wait.h>
#include <thread>

using namespace automatic_fixture;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {
// session_renderer binds one owner token for its lifetime. Restart in this
// process with a new owner, always using queue 1, sequence 1 and slot 0.
void draw(const RealtimeOptions& options, std::string_view guest, std::string_view rejection) {
    const auto input = submission(guest);
    std::stop_source stop;
    std::function<void(std::stop_token)> start;
    auto render = session_renderer(options, &start);
    start(stop.get_token());

    std::jthread cancel;
    if (rejection == "cancelled") {
        cancel = std::jthread([&](std::stop_token done) {
            while (!done.stop_requested()) {
                if (fs::exists(options.shader_requests / "held")) {
                    stop.request_stop();
                    return;
                }
                std::this_thread::sleep_for(5ms);
            }
        });
    }

    unsigned flips{};
    try {
        const auto completed = render_submission(render, input, stop.get_token(), [&](const RealtimeCompletion& frame) {
            ++flips;
            if (frame.queue != 1 || frame.sequence != 1 || frame.flip_handle != 1 || frame.flip_slot != 0)
                throw std::logic_error("wrong_session_completion");
        });
        if (!rejection.empty() || flips != 1) throw std::logic_error("unexpected_session_flip");
        std::cout.write(reinterpret_cast<const char*>(completed.rgba.data()), completed.rgba.size());
    } catch (const gpu::Error& e) {
        if (flips || rejection != e.reason) throw;
    } catch (const std::runtime_error& e) {
        if (flips || rejection != e.what()) throw;
    }
}
}

int main(int argc, char** argv) try {
    if (argc != 2) return 2;
    const fs::path root = argv[1];
    auto tools = automatic_window_tools(true, true, false, false, std::getenv("PS5_WINDOW_SHADER_EXPORTER"),
                                        std::getenv("METAL_BIN_DIR"));
    if (!tools->error.empty()) {
        std::cerr << tools->error << '\n';
        return 77;
    }

    auto session = [&](std::string_view name, std::string_view store, std::string_view guest,
                       std::string_view rejection = {}) {
        std::cerr << "SESSION " << name << '\n';
        RealtimeOptions options;
        options.async_gpu = false;
        options.prepare_shaders = true;
        options.shader_library = root / "empty";
        options.shader_store = root / store;
        options.shader_requests = root / name;
        options.shader_exporter = name.starts_with("changed-") ? root / "alternate" : tools->root;
        draw(options, guest, rejection);
        // The renderer and its setup callback have both released ownership.
        if (::waitpid(-1, nullptr, WNOHANG) != -1 || errno != ECHILD ||
            fs::exists(options.shader_requests / "exporter"))
            throw std::logic_error("shader_worker_leak");
        if (!rejection.empty()) {
            for (const auto& item : fs::recursive_directory_iterator(options.shader_store))
                if (item.is_regular_file() && (item.path().parent_path() == options.shader_store ||
                                               item.path().extension() == ".json"))
                    throw std::logic_error("rejected_shader_published");
        }
    };

    session("cold-a", "one", "cold");
    session("cold-b", "two", "swapped");
    session("cold-return", "three", "cold");

    session("held-a", "shared", "cold", "cancelled");
    session("stale-b", "shared", "swapped", "ordered_metal_pack_capture_mismatch");
    session("retry-b", "shared", "swapped");
    session("retry-a", "shared", "cold");

    session("warm-a", "shared", "cold");
    session("warm-b", "shared", "swapped");
    session("warm-return", "shared", "rebound");
    session("descriptor", "shared", "descriptor");
    session("changed-cold", "shared", "cold");
    session("changed-warm", "shared", "rebound");
} catch (const gpu::Error& e) {
    std::cerr << "reason=" << e.reason << '\n';
    return std::string_view(e.reason) == "metal_unavailable" ? 77 : 1;
} catch (const std::exception& e) {
    std::cerr << "reason=" << e.what() << '\n';
    return std::string_view(e.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
