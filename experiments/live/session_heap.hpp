#pragma once
#include "checkpoint/archive.hpp"
#include "startup_mapping.hpp"

namespace ps5::runtime::live_profile {
struct SessionHeap {
    StartupHeap arenas;
    checkpoint::Digest identity;
};

// The native archive binds the heap chosen before guest memory is mapped.
inline SessionHeap session_heap(bool extended, checkpoint::Hash hash) {
    if (!extended) return {StartupHeap::extended, hash.finish()};
    hash.string("secondary-heap-v1");
    hash.scalar(services::Heap::expanded_capacity);
    return {StartupHeap::expanded, hash.finish()};
}
}
