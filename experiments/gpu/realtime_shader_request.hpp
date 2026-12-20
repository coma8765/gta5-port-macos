#pragma once

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <stdexcept>
#include <stop_token>
#include <sys/stat.h>
#include <thread>

namespace ps5::gpu {
inline void create_shader_requests(const std::filesystem::path& directory) {
    if (mkdir(directory.c_str(), 0700) != 0)
        throw std::runtime_error("realtime_shader_request_directory_create_failed");
}

// The external compiler publishes export.ready last, after closing the pack.
// Markers are scoped to a new session directory and a single submission.
inline void wait_for_shader_export(const std::filesystem::path& request, std::stop_token stop,
                                   std::chrono::steady_clock::time_point deadline) {
    using namespace std::chrono;
    for (;;) {
        if (stop.stop_requested()) throw std::runtime_error("cancelled");
        if (std::filesystem::exists(request / "export.failed")) throw std::runtime_error("realtime_export_failed");
        if (steady_clock::now() >= deadline) throw std::runtime_error("realtime_export_timeout");
        if (std::filesystem::exists(request / "export.ready")) return;
        std::this_thread::sleep_until(std::min(deadline, steady_clock::now() + milliseconds(50)));
    }
}
}
