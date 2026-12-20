#pragma once

#include "runtime/bounded.hpp"

#include <filesystem>

namespace ps5::runtime::live_profile {
struct RealtimeOptions {
    std::filesystem::path shader_library;
    std::filesystem::path shader_requests;
    std::filesystem::path sample_directory;
    std::filesystem::path gameplay_directory;
    unsigned frames{1000};
    std::optional<gpu::Word> extended_after;
    bool headless_audio{};
    bool pad_stdin{};
    bool compact_readbacks{};
    bool async_gpu{true};
    bool frame_lag{true};
    bool worker_optimizations{true};
    bool benchmark_advance{}, benchmark_record{};
};

void bind_realtime(Limits&, const RealtimeOptions&);
}
