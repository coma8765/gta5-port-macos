#include "realtime_shader_cache.hpp"
#include "realtime_shader_relocation.hpp"
#include <sstream>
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

bool test_relocation_guards() {
    using namespace ps5::gpu::realtime_relocation;
    const std::string digest(64, 'a');
    const auto parse = [](const std::string& text) {
        std::istringstream input(text);
        return read_certificates(input);
    };
    const std::string schema = "gfx1010-srt-v1\n";
    const auto valid = schema + "256 48 " + digest + "\n";
    const auto certs = parse(valid);
    if (certs.size() != 1 || certs[0].sha256 != digest || certs[0].code_bytes != 256 ||
        certs[0].table_bytes != 48) return false;
    if (!parse("").empty() || !parse("other 256 48 " + digest).empty() ||
        !parse(valid + "256 48").empty() || !parse(valid + "256 48 xyz").empty() ||
        !parse(schema + "255 48 " + digest).empty() || !parse(schema + "256 132 " + digest).empty())
        return false;
    if (!covers_table(48, 48, 0x3c) || covers_table(0, 48, 0x3c) ||
        covers_table(48, 44, 0x3c) || covers_table(48, 132, 0x3c) ||
        covers_table(48, 48, 0x3d)) return false;
    std::array<uint8_t, 8> selectors{0, 0, 0, 0, 1, 0, 0, 0};
    if (!packed_selectors(selectors)) return false;
    selectors[7] = 1;
    return !packed_selectors(selectors);
}

int main() {
    if (!test_relocation_guards()) return 28;
    // A legacy shader subtracts the exact original start. A smaller ID
    // would wrap before modulo, even for a matching residue.
    RealtimeShaderCacheEntries phases;
    OrderedReplayArtifact legacy{};
    legacy.draw.first_vertex = 10;
    legacy.draw.vertex_count = 6;
    legacy.basis_offset = 10;
    phases.remember("old", legacy);
    phases.index_range("triangles", "old");
    if (!phases.lookup_range("triangles", 13, 9) || phases.lookup_range("triangles", 7, 6) ||
        phases.lookup_range("triangles", 11, 6) || phases.lookup_range("triangles", 10, 4) ||
        phases.lookup_range("triangles", 10, 0) || phases.lookup_range("other", 10, 6) ||
        phases.lookup_range("triangles", INT32_MAX, 3)) return 23;
    auto canonical = legacy;
    canonical.basis_offset = 1;
    phases.remember("canonical", canonical);
    phases.index_range("triangles", "canonical");
    phases.index_range("triangles", "old");
    std::string source;
    if (!phases.lookup_range("triangles", 1, 3, &source) || source != "canonical") return 24;
    canonical.basis_offset = 2;
    phases.remember("wrong", canonical);
    phases.index_range("triangles", "wrong");
    if (phases.lookup_range("triangles", 2, 3)) return 25;
    canonical.draw.first_vertex = 5;
    phases.remember("second", canonical);
    phases.index_range("triangles", "second");
    if (!phases.lookup_range("triangles", 2, 3) || !phases.lookup_range("triangles", 4, 3)) return 26;
    canonical.storage = OrderedStorageRange{};
    if (canonical.accepts_range(5, 6)) return 27;

    // Unrecognized rewrites and storage proofs remain exact-only.
    RealtimeShaderCacheEntries ranges;
    ranges.reserve_seeds(1023);
    OrderedReplayArtifact fixed{};
    ranges.remember("lowered", fixed);
    ranges.index_range("family", "lowered");
    if (ranges.lookup_range("family")) return 19;
    fixed.range_independent = true;
    fixed.storage = OrderedStorageRange{};
    ranges.remember("proof", fixed);
    ranges.index_range("family", "proof");
    if (ranges.lookup_range("family")) return 20;
    fixed.storage.reset();
    ranges.remember("ordinary", fixed);
    ranges.index_range("family", "ordinary");
    if (!ranges.lookup_range("family") || ranges.lookup_range("different")) return 21;
    ranges.remember("other", {});
    if (ranges.lookup_range("family")) return 22;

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

    RealtimeShaderCacheEntries lazy;
    lazy.reserve_seeds(1023);
    lazy.remember("a", {});
    lazy.remember("b", {});
    if (lazy.lookup("a") || !lazy.lookup("b")) return 16;
    for (size_t i=0; i<1023; ++i)
        if (!lazy.seed(std::to_string(i), {})) return 17;
    if (lazy.size() != 1024 || !lazy.lookup("b")) return 18;

    char root[] = "shader-cache-XXXXXX";
    if (!mkdtemp(root)) return 10;
    const bool passed = test_requests(std::filesystem::path(root) / "requests");
    std::filesystem::remove_all(root);
    if (!passed) return 11;
}
