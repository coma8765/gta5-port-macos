#pragma once

#include "gpu/compiled_draw.hpp"
#include <array>
#include <filesystem>

namespace ps5::gpu {
// Derived from the pass snapshot, never from the exported pair.
struct IndexedPairRequest {
    size_t ordinal, offset;
    DrawPacket index;
    Word base_vertex;
    Address vertex_entry, fragment_entry;
    Word target_mask, shader_mask, export_formats;
};

struct IndexedTranslation {
    std::vector<uint8_t> source, abi;
};

struct IndexedPair {
    CompiledDraw draw;
    IndexedTranslation vertex, fragment;
};

// Pin supplied independently by the trusted compiler job. Reading a hash
// from the same directory at import time does not authenticate Metal code.
using IndexedManifestHash = std::array<uint8_t,32>;
IndexedPair import_indexed_pair(const SubmissionCapture&, const IndexedPairRequest&,
                                const std::filesystem::path& root, const IndexedManifestHash&);
}
