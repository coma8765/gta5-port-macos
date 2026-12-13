#include "profile.hpp"
#include "runtime/preflight.hpp"
#include <iostream>

int main(int argc, char** argv) {
    using namespace ps5::runtime;
    if (argc != 2) return 2;
    auto report = preflight(argv[1], Request::check, live_profile::profile(live_profile::Through::video_out));
    std::cout << report.json << '\n';
    return report.complete && std::cout ? 0 : 1;
}
