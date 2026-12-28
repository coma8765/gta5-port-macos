#pragma once

#include "scoped_ordered_indexed.hpp"
#include "../gpu/indexed_pair.hpp"

namespace ps5::runtime::live_profile {
// Only the synchronous binder receives the imported bytes. It still has
// to prove vertex streams, guest buffer extents, sampling and raster state.
using IndexedPairRenderer = std::function<std::vector<uint8_t>(
    const IndexedPassRequest&, const gpu::IndexedPair&)>;

inline VerifiedIndexedDraw indexed_pack_provider(std::filesystem::path root,
        std::vector<gpu::IndexedManifestHash> pins, IndexedPairRenderer render) {
    if (!render || pins.empty()) return {};
    return [root=std::move(root),pins=std::move(pins),render=std::move(render)](const IndexedPassRequest& r) {
        const auto& pass = r.bindings;
        if (r.ordinal >= pins.size()) throw gpu::Error{"missing_indexed_pair",pass.draw};
        const auto vs = indexed_detail::program(r.capture,pass.sh,true,pass.draw);
        const auto ps = indexed_detail::program(r.capture,pass.sh,false,pass.draw);
        const gpu::IndexedPairRequest request{r.ordinal,pass.draw,pass.index,
            indexed_detail::get(pass.uc,0x24a),vs.entry,ps.entry,
            indexed_detail::get(pass.cx,0x8e),indexed_detail::get(pass.cx,0x8f),
            indexed_detail::get(pass.cx,0x1c5)};
        const auto pair = gpu::import_indexed_pair(r.capture,request,root,pins[r.ordinal]);
        return render(r,pair);
    };
}
}
