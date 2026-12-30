#include "scoped_indexed_live.hpp"
#include "scoped_mixed_retained.hpp"
#include <cstdlib>

namespace ps5::runtime::live_profile {
std::optional<IndexedCompilerTools> indexed_live_tools(
        const std::filesystem::path& window_exporter, const std::filesystem::path& window_store) {
    const auto path = [](const char* name) {
        const auto* value = std::getenv(name);
        return std::filesystem::path(value ? value : "");
    };
    IndexedCompilerTools tools{LIVE_INDEXED_PYTHON,LIVE_INDEXED_PACK,
        path("PS5_INDEXED_FIRST_DRAW"),path("PS5_INDEXED_SPIRV_VAL"),path("PS5_INDEXED_TRANSLATE_STAGE")};
    // An explicit override is a single set. Never complete a partial set
    // from the installation. The job rejects missing or relative paths.
    if (!tools.first_draw.empty() || !tools.spirv_val.empty() || !tools.translate_stage.empty())
        return tools;
    if (window_exporter.empty()) return {};
    tools.first_draw = window_exporter / "compiler-x86-build/first_draw";
    tools.spirv_val = window_exporter / "spirv-tools-build/tools/spirv-val";
    tools.translate_stage = window_exporter / "metal-build/translate_stage";
    if (!window_store.empty()) tools.translation_cache = window_store / "indexed";
    return tools;
}

IndexedMetalProvider live_indexed_provider(const IndexedCompilerJob& job, const IndexedRasterQueue& raster) {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device.hasUnifiedMemory) return {};
        return IndexedMetalFactory::make([device newCommandQueue],job.root(),job.pins(),raster);
    }
}

std::unique_ptr<gpu::metal::OrderedRuns> IndexedLiveQueue::display(
        const IndexedLiveInventory& inventory, const MixedIndexedBindings& bindings,
        ScopedWriteSet& journal, gpu::TiledSurface surface, gpu::metal::InitialColor8 initial,
        Projection project) const {
    @autoreleasepool {
        require_active();
        const auto& plan = bindings.plan;
        const auto first = plan.pre_wait_count;
        if (!tools || !plan.handle || first>=plan.draws.size() || bindings.suffix.empty() ||
            bindings.suffix.front().first_ordinal!=first || bindings.display.empty() ||
            plan.draws[first]<=plan.render_wait || !project)
            throw std::runtime_error("invalid_indexed_display");
        const auto& draw = bindings.display.front();
        const gpu::IndexedAttachment target{gpu::IndexedAttachmentFormat::bgra8_tiled,
            {surface.address,surface.size},{draw.mask_address,draw.mask_bytes},
            surface.width,surface.height,surface.row_bytes()};
        const auto& inherited = raster.inherited(inventory.diagnostic());
        std::vector<IndexedPassRaster> states;
        for (const auto& batch : bindings.suffix)
            for (const auto& pass : batch.passes)
                states.push_back(indexed_pass_raster(pass,target,inherited));
        struct DisplayRun {
            const MixedIndexedBindings& bindings;
            const IndexedLiveInventory& inventory;
            std::span<const size_t> offsets;
            ScopedWriteSet& journal;
            std::stop_token stop;
            Projection project;
        } run{bindings,inventory,std::span(plan.draws).subspan(first),journal,stop,std::move(project)};
        const auto device = MTLCreateSystemDefaultDevice();
        if (!device.hasUnifiedMemory) throw std::runtime_error("invalid_indexed_device_or_stage");
        auto queue = [device newCommandQueue];
        auto layers = retained_detail::prepare_layers(queue,run,target,bindings.suffix,states,
            retained_detail::compiler(run,*tools,first));
        return gpu::prepare_compiled_display(queue,layers,initial);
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
