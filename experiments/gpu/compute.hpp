#pragma once
#include "gpu/commands.hpp"
#include <memory>

// A serial, synchronous session on one Metal device. The output is only
// published after successful completion, so host input and output can alias.
class ComputeRenderer {
    friend struct MixedEncoder;
    struct Resources;
    std::unique_ptr<Resources> resources;

public:
    ComputeRenderer();
    ~ComputeRenderer();
    int run(std::span<const ps5::gpu::Word> code, std::span<const ps5::gpu::Word> input,
            std::span<ps5::gpu::Word> output);
    // RDNA uses a single exact-sized workgroup, one uint per local x.
    int run_rdna(std::span<const ps5::gpu::Word> code, std::span<const ps5::gpu::Word> input,
                 std::span<ps5::gpu::Word> output);
    unsigned compilations() const;
};
