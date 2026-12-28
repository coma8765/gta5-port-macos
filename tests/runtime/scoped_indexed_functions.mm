#include "indexed_pair_metal.hpp"

bool check_indexed_functions(const ps5::gpu::IndexedPair& pair) {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device || !device.hasUnifiedMemory) return true; // Journal tests also run without Metal.
        const auto f = ps5::gpu::indexed_pair_functions(device,pair);
        return [f.vertex.name isEqual:@"vertex_main"] && [f.fragment.name isEqual:@"fragment_main"] &&
               [f.vertex.name isEqual:f.vertex_abi[@"entry_point"]] &&
               [f.fragment.name isEqual:f.fragment_abi[@"entry_point"]];
    }
}
