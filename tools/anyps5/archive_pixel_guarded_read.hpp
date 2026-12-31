#pragma once

#include "archive_pixel_predicates.hpp"
#include "archive_smem.hpp"

namespace archive_graphics {
// Record a symbolic request only after proving the wave reaches this load.
// ScalarMemory checks the entire descriptor definition and pending words.
// bind() resolves the resulting parent chain against this draw's user bank
// and snapshots. No descriptor bytes are cached across requests.
inline bool pixel_scalar_read(const ShaderRecompiler::RdnaInstruction& i,
                              PixelPredicates& pred, ScalarMemory& sm,
                              PixelStage& stage, std::string& args, auto require) {
    using K = ShaderRecompiler::RdnaOperandKind;
    using Activity = PixelPredicates::Activity;
    switch (pred.activity()) {
    case Activity::inactive: return false;
    case Activity::unresolved:
        throw std::runtime_error("unproven pixel scalar read path at byte " +
                                 std::to_string(i.programCounter));
    case Activity::active: break;
    }
    const auto dst = pred.physical(i.destination);
    const auto count = i.dataDwordCount;
    require((i.destination.kind == K::ScalarRegister || i.destination.kind == K::VccLo ||
             i.destination.kind == K::VccHi) && count > 0 && count <= 16);
    scalar_load(sm,stage.reads,args,i,dst);
    for (unsigned n = 0; n < count; ++n) pred.overwrite(dst+n,require);
    return true;
}
}
