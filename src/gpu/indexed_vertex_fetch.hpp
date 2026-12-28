#pragma once

#include "gpu/buffer_view.hpp"

namespace ps5::gpu {
// Strict callers require every record to exist. The direct draw path can
// opt into the verified nonempty, zero-offset OOB_SELECT=0 prefix rule.
enum class IndexedInstanceBounds { strict, zero_select };

inline bool indexed_instance_prefix(Word attr, Word flags) {
    return (attr & (1u<<26)) && !((attr>>14)&4095) && !((flags>>28)&3);
}

struct IndexedVertexFetch {
    std::array<Word,4> descriptor;
    Address address;
    Word components, bytes, stride;
    bool instance;
    Word first, last;
};

// The caller supplies the selected V# and effective vertex interval.
// The returned descriptor and address include the attribute byte offset.
inline IndexedVertexFetch decode_indexed_vertex_fetch(Word attr, std::array<Word,4> d,
        Word minimum, Word maximum, Word instances, size_t packet_offset,
        IndexedInstanceBounds bounds = IndexedInstanceBounds::strict) {
    // DecodeVertexStageInfo replaces format and selectors before
    // adding the selected attribute offset to the V# address.
    if (const Word packed = (attr>>5)&511) {
        const Word n = (packed&3)+1;
        const Word selectors = 4 | ((n>1?5:0)<<3) | ((n>2?6:0)<<6) | ((n>3?7:1)<<9);
        d[3] = (d[3]&~0x7ffffu) | ((packed>>2)<<12) | selectors;
    }
    Word components, bytes = 4;
    switch (d[3]) {
    case 0x14204: components = 1; break;
    case 0x1b22c: case 0x1d22c: components = 2; break;
    case 0x38fac: case 0x39fac: case 0x3cfac: components = 4; break;
    case 0x4022c: components = 2; bytes = 8; break;
    case 0x4a3ac: components = 3; bytes = 12; break;
    case 0x4dfac: components = 4; bytes = 16; break;
    default: throw Error{"unsupported_indexed_vertex_format",packet_offset};
    }
    const Word offset = (attr>>14)&4095, stride = d[1]>>16;
    const bool instance = (attr>>26)&1;
    if (!instances || minimum > maximum)
        throw Error{"invalid_indexed_vertex_extent",packet_offset,0,0,"resource"};
    const Word first = instance ? 0 : minimum, last = instance ? instances-1 : maximum;
    const Address base = d[0] | (Address(d[1]&65535)<<32);
    const bool padded = bounds == IndexedInstanceBounds::zero_select && indexed_instance_prefix(attr,d[3]);
    if (!base || base%4 || offset%4 || stride%4 || stride > 2048 ||
        offset+bytes > stride || !d[2] || (last >= d[2] && !padded))
        throw Error{"invalid_indexed_vertex_extent",packet_offset,0,0,"resource"};
    check_resource_range(base,Address(stride)*d[2]);
    d[0] = Word(base+offset);
    d[1] = (stride<<16) | Word((base+offset)>>32);
    return {d,base+offset,components,bytes,stride,instance,first,last};
}
}
