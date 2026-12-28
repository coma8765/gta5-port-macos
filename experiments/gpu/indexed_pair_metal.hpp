#pragma once
#import <Metal/Metal.h>
#include "indexed_pair.hpp"

namespace ps5::gpu {
struct IndexedFunctions {
    id<MTLFunction> vertex, fragment;
    NSDictionary *vertex_abi, *fragment_abi;
};

// Use the replay queue's device. No disk access or encoder creation.
IndexedFunctions indexed_pair_functions(id<MTLDevice>, const IndexedPair&);
}
