#include "realtime_shader_cache.hpp"
#include "realtime_shader_cache_entries.hpp"
#include "realtime_shader_request.hpp"

#include <unistd.h>
#include <fstream>

using namespace ps5::gpu;

bool test_requests(const std::filesystem::path& directory) {
    using namespace std::chrono;
    if (!realtime_shader_index_missing(directory)) return false;
    create_shader_requests(directory);
    if (!realtime_shader_index_missing(directory)) return false;
    const auto index = directory / "index.json";
    std::ofstream(index) << "{";
    if (realtime_shader_index_missing(directory) || realtime_shader_index_missing(index)) return false;
    std::filesystem::remove(index);
    std::filesystem::create_symlink("absent", index);
    if (realtime_shader_index_missing(directory) || realtime_shader_index_missing(index)) return false;

    auto fails = [](auto action, std::string_view expected) {
        try { action(); }
        catch (const std::runtime_error& error) { return expected == error.what(); }
        return false;
    };
    auto wait = [&](std::stop_token token = {}, milliseconds timeout = seconds(1)) {
        wait_for_shader_export(directory, token, steady_clock::now() + timeout);
    };
    if (!fails([&] { wait({}, milliseconds(10)); }, "realtime_export_timeout")) return false;
    std::ofstream(directory / "export.ready") << "1";
    wait();
    if (!fails([&] { create_shader_requests(directory); }, "realtime_shader_request_directory_create_failed"))
        return false;
    std::stop_source stop;
    stop.request_stop();
    if (!fails([&] { wait(stop.get_token()); }, "cancelled")) return false;
    std::ofstream(directory / "export.failed") << "1";
    return fails([&] { wait(); }, "realtime_export_failed");
}

int main() {
    RealtimeShaderCacheEntries cache;
    for (size_t i = 0; i < 1022; ++i)
        if (!cache.seed(std::to_string(i), {})) return 1;
    if (cache.seed("0", {})) return 2;

    OrderedReplayArtifact first{};
    first.draw.sequence = 42;
    cache.remember("a", first);
    cache.remember("b", {});
    if (cache.size() != 1024 || cache.lookup("missing")) return 3;
    if (!cache.lookup("a")) return 4;
    cache.remember("c", {});
    if (cache.lookup("b") || !cache.lookup("c") || cache.size() != 1024) return 5;

    cache.remember("a", {});
    cache.remember("d", {});
    const auto* retained = cache.lookup("a");
    if (!retained || retained->draw.sequence != 42 || cache.lookup("c") || !cache.lookup("d")) return 6;
    for (size_t i = 0; i < 1022; ++i)
        if (!cache.lookup(std::to_string(i))) return 7;

    RealtimeShaderCacheEntries pinned;
    for (size_t i = 0; i < 1024; ++i)
        if (!pinned.seed(std::to_string(i), {})) return 8;
    pinned.remember("extra", first);
    if (pinned.size() != 1024 || pinned.lookup("extra") || pinned.seed("extra", {})) return 9;

    RealtimeShaderCacheEntries extended(RealtimeShaderCacheEntries::Capacity::extended);
    if (cache.capacity() != 1024 || extended.capacity() != 4096) return 12;
    for (size_t i = 0; i < 4095; ++i)
        if (!extended.seed(std::to_string(i), {})) return 13;
    OrderedReplayArtifact shared{};
    shared.shared_draw = std::make_shared<const CompiledDraw>();
    extended.remember("cold", shared);
    if (extended.seed("overflow", {}) || extended.size() != 4096) return 14;
    extended.remember("replacement", shared);
    const auto* replacement = extended.lookup("replacement");
    if (extended.lookup("cold") || !extended.lookup("4094") || !replacement ||
        replacement->shared_draw != shared.shared_draw || extended.size() != 4096) return 15;

    char root[] = "shader-cache-XXXXXX";
    if (!mkdtemp(root)) return 10;
    const bool passed = test_requests(std::filesystem::path(root) / "requests");
    std::filesystem::remove_all(root);
    if (!passed) return 11;
}
