#pragma once

#include "runtime/bounded.hpp"

#include <filesystem>

namespace ps5::runtime::live_profile {
struct RealtimeOptions {
    std::filesystem::path shader_library;
    std::filesystem::path sample_directory;
    unsigned frames{1000};
    bool headless_audio{};
    bool pad_stdin{};
};

void bind_realtime(Limits&, const RealtimeOptions&);
}
