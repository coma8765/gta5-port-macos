#include "live.hpp"
#include <iostream>

using namespace ps5::runtime;

int main() {
    std::stop_source cancelled;
    cancelled.request_stop();
    for (auto mode : {LiveMode::prepare, LiveMode::prepare_atexit, LiveMode::first_call,
                      LiveMode::init_env, LiveMode::register_callbacks, LiveMode::prepare_init, LiveMode::dt_init,
                      LiveMode::prepare_main, LiveMode::guest_main,
                      LiveMode::prepare_intent, LiveMode::game_intent,
                      LiveMode::prepare_video, LiveMode::video_out,
                      LiveMode::prepare_user, LiveMode::user_service, LiveMode::prepare_pad, LiveMode::pad_init,
                      LiveMode::prepare_initial, LiveMode::initial_user, LiveMode::prepare_open, LiveMode::pad_open}) {
        for (bool expired : {false, true}) {
            Limits limits;
            if (expired) limits.timeout = std::chrono::milliseconds::zero();
            else limits.cancel = cancelled.get_token();
            // A limit already reached must win over even the first open.
            auto report = live("missing-source", mode, limits);
            const auto& r = report.result;
            if (r.reason != (expired ? "deadline" : "cancelled") || r.executed ||
                r.dispatches || report.verified || report.unchanged.has_value()) {
                std::cerr << r.reason << '\n';
                return 1;
            }
        }
    }
}
