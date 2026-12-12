#pragma once

#include <filesystem>
#include <string>

namespace ps5::runtime {
enum class Request { inspect, check };

struct Report {
    std::string json;
    bool complete;
};

// A completed static check can still report startup blockers.
Report preflight(const std::filesystem::path& source, Request request);

#ifdef __APPLE__
// Private images are never sent to the generated execution harness.
Report bounded_preflight(const std::filesystem::path& image);
#endif
}
