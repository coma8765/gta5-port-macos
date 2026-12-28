#pragma once
#include "checkpoint/archive.hpp"
#include "startup_mapping.hpp"

namespace ps5::runtime::live_profile {
struct SessionHeap {
    StartupHeap arenas;
    checkpoint::Digest identity;
};

// Choose the layout before reserving guest ranges. An old snapshot can
// narrow an extended launch to the original heap. Only the host can grant
// a larger one. Archive::load still verifies the complete file and identity
// before restoring any state, including if the file changed after this read.
inline SessionHeap session_heap(bool extended, const char* load, checkpoint::Hash hash) {
    auto original = hash;
    const auto legacy = original.finish();
    if (!extended) return {StartupHeap::extended, legacy};
    hash.string("secondary-heap-v1");
    hash.scalar(services::Heap::expanded_capacity);
    const auto expanded = hash.finish();
    if (load) {
        std::unique_ptr<FILE, decltype(&fclose)> file(fopen(load, "rb"), fclose);
        struct stat st{};
        checkpoint::Digest saved{};
        if (!file || fstat(fileno(file.get()), &st) || !S_ISREG(st.st_mode) ||
            fread(saved.data(), 1, saved.size(), file.get()) != saved.size())
            throw std::runtime_error("checkpoint_invalid");
        if (saved == legacy) return {StartupHeap::extended, legacy};
        if (saved != expanded) throw std::runtime_error("checkpoint_incompatible");
    }
    return {StartupHeap::expanded, expanded};
}
}
