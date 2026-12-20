#include "realtime_shader_cache_entries.hpp"

using namespace ps5::gpu;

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
}
