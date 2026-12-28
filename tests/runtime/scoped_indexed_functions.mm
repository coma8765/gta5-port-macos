#include "scoped_indexed_metal.hpp"

using namespace ps5;
using namespace ps5::runtime::live_profile;

IndexedMetalProvider generated_metal_provider(std::filesystem::path root,
        std::vector<gpu::IndexedManifestHash> pins, indexed_detail::Bank inherited) {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        return IndexedMetalFactory::make([device newCommandQueue],std::move(root),std::move(pins),
                                      std::move(inherited));
    }
}
