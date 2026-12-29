#pragma once

#include "realtime.hpp"

#include <filesystem>
#include <functional>
#include <stop_token>
#include <string>

namespace ps5::runtime::live_profile {
struct Window;
struct RealtimeOptions {
    Window* window{};
    std::filesystem::path shader_library;
    std::filesystem::path shader_requests, shader_exporter, shader_game;
    std::string shader_compiler_error;
    std::filesystem::path sample_directory;
    std::filesystem::path menu_trace;
    bool benchmark_neutral{};
    std::filesystem::path gameplay_directory;
    std::filesystem::path shader_store;
    bool prepare_shaders{};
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

SessionRender session_renderer(RealtimeOptions, std::function<void(std::stop_token)>* prepare = nullptr);
void bind_realtime(Limits&, const RealtimeOptions&);
}
