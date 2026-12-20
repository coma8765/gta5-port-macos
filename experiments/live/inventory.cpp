#include "profile.hpp"
#include "runtime/preflight.hpp"
#include <iostream>
#include <string_view>

int main(int argc, char** argv) {
    using namespace ps5::runtime;
    if (argc == 3 && std::string_view(argv[1]) == "--compare") {
        auto bare = preflight(argv[2], Request::check);
        // bind_realtime sets continue_submission, enabling progression in start.cpp.
        auto launch = preflight(argv[2], Request::check,
            live_profile::profile(live_profile::Through::launch, /*dynamic_agc=*/true,
                                  /*progression=*/true, /*headless_audio=*/true));
        std::cout << R"({"bare":)" << bare.json << R"(,"launch":)" << launch.json << "}\n";
        return bare.complete && launch.complete && std::cout ? 0 : 1;
    }
    if (argc != 2) return 2;
    auto report = preflight(argv[1], Request::check, live_profile::profile(live_profile::Through::video_out));
    std::cout << report.json << '\n';
    return report.complete && std::cout ? 0 : 1;
}
