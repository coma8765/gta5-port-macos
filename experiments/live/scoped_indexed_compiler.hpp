#pragma once

#include "../gpu/indexed_pair.hpp"
#include <stop_token>
#include <memory>

namespace ps5::runtime::live_profile {
// Absolute paths supplied by the trusted host configuration. No path or
// expected hash is taken from the shader store or the pack being checked.
struct IndexedCompilerTools {
    std::filesystem::path python, indexed_pack, first_draw, spirv_val, translate_stage;
    std::filesystem::path translation_cache{};
};

// Run after resource capture, with the independent plan's draw offsets.
// Keep the job alive through the synchronous IndexedMetalFactory replay.
class IndexedCompilerJob {
    std::string directory;
    std::vector<gpu::IndexedManifestHash> manifests;
    friend class IndexedWindowBatch;
    IndexedCompilerJob();
public:
    IndexedCompilerJob(const IndexedCompilerTools&, const gpu::SubmissionCapture&,
                       std::span<const size_t> draws, std::stop_token = {},
                       std::span<const uint32_t> link = {});
    static gpu::IndexedPair compile_window(const IndexedCompilerTools&, const gpu::SubmissionCapture&,
            const gpu::IndexedPairRequest&, std::span<const uint8_t> context, std::stop_token);
    IndexedCompilerJob(const IndexedCompilerJob&) = delete;
    IndexedCompilerJob& operator=(const IndexedCompilerJob&) = delete;
    ~IndexedCompilerJob();

    std::filesystem::path root() const { return std::filesystem::path(directory) / "pack"; }
    const auto& pins() const { return manifests; }
};

// One private exporter per contiguous group. Only a single projection
// and its result occupy the workspace at a time.
class IndexedWindowBatch {
    struct State;
    std::unique_ptr<State> state;
public:
    IndexedWindowBatch(const IndexedCompilerTools&, size_t first, size_t count, std::stop_token);
    ~IndexedWindowBatch();
    gpu::IndexedPair compile(const gpu::SubmissionCapture&, const gpu::IndexedPairRequest&,
                             std::span<const uint8_t> context);
};
}
