#pragma once
#include "gpu/capture.hpp"
#include "gpu/bridge.hpp"

#include <filesystem>
#include <string>

namespace ps5::ui {
struct Replay {
    gpu::Capture capture;
    std::optional<gpu::SubmissionCapture> submission;
    std::vector<gpu::Frame> frames;

    static Replay load(const std::filesystem::path& path);
    std::string diagnostics(std::size_t index) const;
};
}
