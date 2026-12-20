#pragma once

#include "compiled_artifact.hpp"

#include <filesystem>

namespace ps5::gpu {

// Experimental cache of validated offline shader translations. A lookup uses
// the current draw's compiler inputs and fails if its variant is absent.
class RealtimeShaderCache {
    struct State;
    std::unique_ptr<State> state;

public:
    explicit RealtimeShaderCache(const std::filesystem::path& directory);
    ~RealtimeShaderCache();
    void remember(const SubmissionCapture&, const CommandEvent&, const OrderedReplayArtifact&);
    OrderedReplayArtifact bind(const SubmissionCapture&, const CommandEvent&);
};

} // namespace ps5::gpu
