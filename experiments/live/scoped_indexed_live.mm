#include "scoped_indexed_live.hpp"
#include "scoped_mixed_retained.hpp"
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

MixedIndexedRenderer live_mixed_renderer(const std::optional<IndexedCompilerTools>& config) {
    if (!config) return {};
    return [tools=*config](const MixedIndexedRun& run) -> size_t {
        @autoreleasepool {
            retained_detail::active(run.stop);
            const auto& first = run.bindings.prefix.at(0).passes.at(0);
            const auto target = resolve_indexed_attachment(first,true);
            if (target.format != IndexedAttachmentFormat::bgra8_tiled || target.color.bytes > (4u<<20))
                throw gpu::Error{"unsupported_retained_attachment",first.draw};
            const auto tiles = gpu::rgba_tiles(target.color.address,target.width,target.height);
            const auto producer = run.dense_producer(target.color,target.width,target.height,0xd1b00f2e);
            std::vector<uint8_t> initial(tiles.size);
            run.journal.read_ordered_image(tiles.address,initial);
            const auto device = MTLCreateSystemDefaultDevice();
            if (!device.hasUnifiedMemory) throw std::runtime_error("invalid_retained_device");
            const auto pixels = replay_mixed_retained([device newCommandQueue],run,target,initial,
                                                       retained_detail::compiler(run,tools));
            retained_detail::active(run.stop);
            run.journal.replace_tiled_image(producer,tiles,initial,pixels);
            return run.offsets.size();
        }
    };
}
}
