#include "scoped_indexed_live.hpp"
#include "scoped_indexed_metal.hpp"
#include <cstdlib>

namespace ps5::runtime::live_profile {
std::optional<IndexedCompilerTools> indexed_live_tools() {
    const auto path = [](const char* name) {
        const auto* value = std::getenv(name);
        return std::filesystem::path(value ? value : "");
    };
    IndexedCompilerTools tools{LIVE_INDEXED_PYTHON,LIVE_INDEXED_PACK,
        path("PS5_INDEXED_FIRST_DRAW"),path("PS5_INDEXED_SPIRV_VAL"),path("PS5_INDEXED_TRANSLATE_STAGE")};
    if (tools.first_draw.empty() && tools.spirv_val.empty() && tools.translate_stage.empty()) return {};
    // IndexedCompilerJob rejects partial or relative paths before spawn.
    return tools;
}

IndexedMetalProvider live_indexed_provider(const IndexedCompilerJob& job, const IndexedRasterQueue& raster) {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device.hasUnifiedMemory) return {};
        return IndexedMetalFactory::make([device newCommandQueue],job.root(),job.pins(),raster);
    }
}
}
