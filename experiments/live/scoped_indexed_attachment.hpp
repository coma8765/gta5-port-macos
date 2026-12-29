#pragma once
#include "gpu/indexed_attachment.hpp"
#include "scoped_indexed_draw.hpp"

namespace ps5::runtime::live_profile {
using gpu::IndexedAttachmentFormat;

// Layout proof only. Programs, sampled inputs, ordered memory ownership and
// publication still belong to the pass executor. No guest reads or writes.
inline gpu::IndexedAttachment resolve_indexed_attachment(const IndexedPassBindings& pass, bool retained=false) try {
    auto get = [&](uint32_t reg) {
        const auto it = pass.cx.find(reg);
        if (it == pass.cx.end())
            throw gpu::Error{"missing_indexed_attachment_register",pass.draw,0xa000+reg,4};
        return it->second;
    };
    // Other exports can be present but only MRT0 may reach memory.
    // Both physical lanes of an RG16 target must be enabled. A shader
    // still declares a float4 export, including the two discarded lanes.
    const auto mask = get(0x8e);
    if ((mask != 15 && !(mask == 3 && get(0x31c) == 0x40714)) || (get(0x8f) & 15) != 15 || (get(0x1c5) & 15) != 4)
        throw gpu::Error{"unsupported_indexed_attachment_exports",pass.draw};
    return gpu::indexed_attachment_from_cx(get,retained);
} catch (gpu::Error& error) {
    error.offset = pass.draw;
    throw;
}
}
