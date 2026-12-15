#include "Scene.hpp"
#include "macos/runtime_worker.hpp"

#include <csignal>
#include <iostream>
#include <thread>
#include <unistd.h>

namespace {
using namespace ps5;
using namespace ps5::macos;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

volatile std::sig_atomic_t interrupted{};
void interrupt(int) { interrupted = 1; }

struct Probe {
    static constexpr unsigned count = 120;
    bool moved{}, action{}, released{};

    bool run(const std::shared_ptr<RuntimeChannel>& channel) {
        runtime::Limits limits;
        bind_runtime(limits, channel, gpu::Origin::generated);
        Scene scene(limits.pad_input);
        const auto deadline = Clock::now() + 30s;
        while (!interrupted && !channel->cancelled() && Clock::now() < deadline) {
            const auto submitted = channel->submitted();
            const auto retired = channel->retired();
            if (channel->presented() < retired) return false;
            if (retired == count) return moved && action && released;
            if (submitted == count || submitted - retired >= 2) {
                // This worker has no event loop. Poll only when capacity is exhausted.
                std::this_thread::sleep_for(1ms);
                continue;
            }

            // One Pad poll per slot. Do not consume more transitions while full.
            const auto state = scene.step(0);
            auto capture = Scene::capture(state);
            capture.sequence = submitted + 1;
            gpu::FlipRequest flip{};
            const auto target = final_draw_target(capture, flip);
            // Generated fixture only. Live registration comes from VideoOut.
            if (flip.buffer) return false;
            limits.observe_submission(capture, {target.address, 0});
            if (channel->cancelled() || channel->submitted() != capture.sequence) return false;
            moved |= state.x > 160;
            action |= moved && state.action;
            released |= action && !state.action;
        }
        return false;
    }
};
}

int main(int argc, char** argv) {
    if (argc != 3 || std::string_view(argv[1]) != "--generated" ||
        std::string_view(argv[2]) != "--runtime-stdin") return 2;
    std::signal(SIGINT, interrupt);
    auto channel = map_runtime(STDIN_FILENO, false);
    if (!channel || channel->submitted()) return 2;

    Probe probe;
    bool ok{};
    try {
        ok = probe.run(channel);
    } catch (const gpu::Error& error) {
        std::cerr << error.reason << '\n';
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
    }
    if (!ok) channel->cancel();
    std::cout << std::boolalpha << R"({"generated":true,"executed":false,"moved":)" << probe.moved
              << R"(,"action":)" << probe.action << R"(,"released":)" << probe.released
              << R"(,"submitted":)" << channel->submitted()
              << R"(,"presented":)" << channel->presented() << "}\n";
    return ok && std::cout ? 0 : 1;
}
