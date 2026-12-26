#pragma once

#include "gpu/indexed_queue.hpp"
#include "gpu/submission.hpp"

#include <algorithm>
#include <cstring>

namespace ps5::gpu {
// AnyPS5 7251c7a, State.cpp decodeDepthPlane/decodeDepth and DepthSurface.cpp
// DepthSliceBytes/HtileMetadataBytes. Only single-sample, slice zero, mip zero.
// The caller owns coverage, shader results, snapshot freshness,
// cross-resource alias checks and atomic publication of all modified ranges.
// State.cpp decodeDepth/stencilFace. Comparison codes have VkCompareOp
// order. Operations retain the guest encoding (fail, pass, depth fail).
struct IndexedStencilFace {
    Word compare{}, fail{}, pass{}, depth_fail{};
    uint8_t reference{}, compare_mask{}, write_mask{}, op_value{};
};

struct IndexedDepthTests {
    bool depth{}, stencil{}, depth_export{};
    Word compare{};
    IndexedStencilFace front{}, back{};
};

struct IndexedDepthResult {
    bool passed{}, write_depth{};
    uint8_t stencil{};
};

struct IndexedDepthLayout {
    Word width{}, height{}, element{};
    BufferRange depth{}, stencil{}, htile{};
    bool depth_only_keys{}, stencil_keys{}, write_depth{}, write_stencil{};
    IndexedDepthTests tests{};
    Word clear_bits{};
    uint8_t clear_stencil{};
};

template<class Get>
IndexedDepthLayout indexed_depth_layout(Get get, size_t at) {
    // QueueState.hpp BuildInitialContextRegisters. Only use with a complete
    // reduction from initial context. Missing snapshots are never defaults.
    auto initial = [&](Word reg) { return get(reg).value_or(0u); };
    auto read = [&](Word reg) {
        auto value = get(reg);
        if (!value) throw Error{"missing_indexed_register", at, 0xa000 + reg, 4};
        return *value;
    };
    const Word z = read(0x10), s = initial(0x11), view = initial(2), size = read(7);
    const Word control = initial(0x200), render = initial(0);
    const bool stencil = s & 1;
    if (((z & 3) != 1 && (z & 3) != 3) || (z & 0xf11fc) != (24u << 4) ||
        (stencil && (s & 0x11f0) != (24u << 4)) || (view & ~0x03000000u))
        throw Error{"unsupported_indexed_depth_layout", at};
    // DB clear draws require coverage and per-fragment replacements, not a load clear.
    if (render || (control & 8) || ((control & 1) && !stencil))
        throw Error{"unsupported_indexed_depth_control", at};
    IndexedDepthLayout d;
    d.width = (size & 16383) + 1;
    d.height = ((size >> 16) & 16383) + 1;
    d.element = (z & 3) == 1 ? 2 : 4;
    d.write_depth = (control & 6) == 6 && !(view & (1u << 24));
    // Potential writes only. The stencil ops and masks can narrow this.
    d.write_stencil = stencil && (control & 1) && !(view & (1u << 25));
    d.tests.depth = control & 2;
    d.tests.depth_export = initial(0x203) & 1;
    d.tests.compare = (control >> 4) & 7;
    d.tests.stencil = control & 1;
    if (d.tests.stencil) {
        if (initial(0x203) & 6) throw Error{"unsupported_indexed_stencil_export", at};
        const Word ops = initial(0x10b);
        auto face = [&](Word compare, Word op, Word mask) {
            IndexedStencilFace f{compare & 7, op & 15, (op >> 4) & 15, (op >> 8) & 15,
                uint8_t(mask), uint8_t(mask >> 8), uint8_t(d.write_stencil ? mask >> 16 : 0),
                uint8_t(mask >> 24)};
            if (!f.write_mask) f.fail = f.pass = f.depth_fail = 0;
            for (auto code : {f.fail, f.pass, f.depth_fail}) {
                if (code > 9 || ((code == 5 || code == 6 || code == 8 || code == 9) && f.op_value != 1))
                    throw Error{"unsupported_indexed_stencil_op", at};
            }
            return f;
        };
        d.tests.front = face(control >> 8, ops, initial(0x10c));
        d.tests.back = control & 128 ? face(control >> 20, ops >> 12, initial(0x10d)) : d.tests.front;
        auto writes = [](auto f) { return f.fail || f.pass || f.depth_fail; };
        d.write_stencil = writes(d.tests.front) || writes(d.tests.back);
    }
    auto base = [&](Word lo) {
        const Word high = read(lo == 5 ? 0x1e : lo + 8);
        if (high > 255) throw Error{"invalid_indexed_depth_address", at};
        return (Address(high) << 40) | (Address(read(lo)) << 8);
    };
    auto plane = [&](Word lo, Word w, Word h, size_t block, bool writable) {
        const auto address = base(lo);
        const auto bytes = block * ((d.width + w - 1) / w) * ((d.height + h - 1) / h);
        if (!address || address % block || address > (Address{1} << 48) - bytes ||
            (writable && base(lo + 2) != address))
            throw Error{"invalid_indexed_depth_range", at, address, bytes};
        for (auto r : {d.depth, d.stencil})
            if (r.bytes && address < r.address + r.bytes && r.address < address + bytes)
                throw Error{"overlapping_indexed_depth_planes", at, address, bytes};
        return BufferRange{address, bytes};
    };
    d.depth = plane(0x12, d.element == 2 ? 256 : 128, 128, 65536, d.write_depth);
    if (stencil) d.stencil = plane(0x13, 256, 256, 65536, !(view & (1u << 25)));
    if (z & (1u << 29)) {
        d.depth_only_keys = s & (1u << 29);
        d.stencil_keys = stencil && !d.depth_only_keys;
        if (!read(5) || (get(0x2af).value_or(0) & (3u << 19)))
            throw Error{"unsupported_indexed_htile", at};
        d.htile = plane(5, 1024, 512, 32768, false);
        d.clear_bits = initial(0xb);
        if (d.stencil_keys) d.clear_stencil = uint8_t(initial(0xa));
    }
    return d;
}

inline IndexedDepthLayout indexed_depth_layout(const IndexedDrawStep& draw) {
    return indexed_depth_layout([&](Word reg) { return register_value(draw.registers, 0xa000 + reg); },
                                draw.indices.draw_offset);
}

// One covered, surviving sample. Supply final fragment depth (including
// shader export and bias) and stored depth in the same comparison domain.
// Depth quantization, ordering with discard and publication belong to the caller.
inline IndexedDepthResult indexed_depth_test(const IndexedDepthLayout& d, bool front,
        float incoming, float stored, uint8_t stencil) {
    auto compare = [](Word op, auto a, auto b) {
        switch (op) {
            case 0: return false;
            case 1: return a < b;
            case 2: return a == b;
            case 3: return a <= b;
            case 4: return a > b;
            case 5: return a != b;
            case 6: return a >= b;
            case 7: return true;
            default: throw Error{"invalid_indexed_compare", 0};
        }
    };
    const auto& t = d.tests;
    const auto& f = front ? t.front : t.back;
    const bool s = !t.stencil || compare(f.compare, f.reference & f.compare_mask, stencil & f.compare_mask);
    const bool pass = s && (!t.depth || compare(t.compare, incoming, stored));
    uint8_t value = stencil;
    if (t.stencil) {
        switch (!s ? f.fail : pass ? f.pass : f.depth_fail) {
            case 0: break;
            case 1: value = 0; break;
            case 2: value = 255; break;
            case 3: value = f.reference; break;
            case 4: value = f.op_value; break;
            case 5: if (value != 255) ++value; break;
            case 6: if (value) --value; break;
            case 7: value = uint8_t(~value); break;
            case 8: ++value; break;
            case 9: --value; break;
            default: throw Error{"unsupported_indexed_stencil_op", 0};
        }
        value = uint8_t((value & f.write_mask) | (stencil & ~f.write_mask));
    }
    return {pass, pass && d.write_depth, value};
}

// TextureSwizzleEquations.hpp mode 24, slice 0. Returns a byte offset.
// x,y are in texels, b is 1 (S8), 2 (D16_UNORM) or 4 (D32_FLOAT).
inline size_t indexed_depth_offset(Word width, Word b, Word x, Word y) {
    const Word w = b == 4 ? 128 : 256, h = b == 1 ? 256 : 128;
    const size_t block = (y / h) * ((width + w - 1) / w) + x / w;
    const Word low = (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) |
                     ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
    const Word pipes = (((x ^ y) & 24) | (((x >> 1) ^ y) & 32) |
                        (((x << 1) ^ y) & 64)) << 5;
    if (b == 1) return block * 65536 + (low | ((x & 8) << 3) | ((y & 16) << 3) |
        pipes | ((y & 64) << 6) | ((x & 64) << 7) | ((y & 128) << 7) | ((x & 128) << 8));
    if (b == 2) return block * 65536 + ((low << 1) | ((x & 8) << 4) | pipes |
        ((y & 16) << 8) | ((x & 64) << 7) | ((y & 64) << 8) | ((x & 128) << 8));
    return block * 65536 + ((low << 2) | pipes | ((y & 8) << 9) | ((x & 16) << 9) |
                             ((y & 64) << 8) | ((x & 64) << 9));
}

struct IndexedDepthBytes {
    std::vector<uint8_t> depth, stencil, htile;
};

struct IndexedDepthSnapshot {
    std::span<const uint8_t> depth, stencil, htile;
    // Caller proved a covering fill for each still-cleared aspect, including
    // the associated DB clear values, with no newer competing plane writes.
    bool current_fill{};
};

namespace indexed_depth_detail {
struct Clears { bool depth{}, stencil{}; };

inline Clears validate(const IndexedDepthLayout& d, IndexedDepthSnapshot src) {
    auto bytes = [&](Word w, Word h, size_t block) {
        return block * ((d.width + w - 1) / w) * ((d.height + h - 1) / h);
    };
    if (!d.width || !d.height || d.width > 16384 || d.height > 16384 ||
        (d.element != 2 && d.element != 4) ||
        d.depth.bytes != bytes(d.element == 2 ? 256 : 128, 128, 65536) ||
        (d.stencil.bytes && d.stencil.bytes != bytes(256, 256, 65536)) ||
        (d.htile.bytes && d.htile.bytes != bytes(1024, 512, 32768)) ||
        src.depth.size() != d.depth.bytes || src.stencil.size() != d.stencil.bytes ||
        src.htile.size() != d.htile.bytes)
        throw Error{"invalid_indexed_depth_snapshot", 0};
    if (!d.htile.bytes) return {};
    // A zero depth-only key can describe a zero clear or stale metadata.
    // When the entire authoritative plane already encodes +0, both paths
    // yield identical bytes. Read the plane normally, never infer a fill.
    // As for expanded keys, the caller must exclude pending/aliased writes.
    auto zero = [](auto bytes) { return std::ranges::all_of(bytes, [](uint8_t b) { return b == 0; }); };
    if (!src.current_fill && d.depth_only_keys && !d.stencil_keys && !d.clear_bits && zero(src.htile) && zero(src.depth))
        return {};
    // DepthSurface.cpp HtileFillClears, expandedHtileWord. No compressed
    // or mixed tiles. Only accept canonical expanded keys or a proven fill.
    Clears c{};
    for (size_t i = 0; i < src.htile.size(); i += 4) {
        Word word;
        std::memcpy(&word, src.htile.data() + i, 4);
        const bool z = !(word & 15), s = d.stencil_keys && !(word & 0x300);
        if (((z || s) && !src.current_fill) || (i && (z != c.depth || s != c.stencil)) ||
            (!z && (d.stencil_keys ? (word & ~0x3f0u) != 0xfffff00fu : word != 0xfffc000fu)) ||
            (d.stencil_keys && !s && (word & 0x300) != 0x300))
            throw Error{"unsupported_indexed_htile_state", 0, d.htile.address + i, 4};
        c = {z, s};
    }
    return c;
}
} // namespace indexed_depth_detail

// Tight native rows, no floating point conversion. Preserve D32 payloads exactly.
inline IndexedDepthBytes indexed_depth_decode(const IndexedDepthLayout& d, IndexedDepthSnapshot src) {
    auto clear = indexed_depth_detail::validate(d, src);
    Word bits = d.clear_bits;
    if (clear.depth && d.element == 2) {
        if (bits != 0 && bits != 0x3f800000) throw Error{"unsupported_d16_clear", 0};
        bits = bits ? 65535 : 0;
    }
    IndexedDepthBytes result;
    result.depth.resize(size_t(d.width) * d.height * d.element);
    if (d.stencil.bytes) result.stencil.resize(size_t(d.width) * d.height);
    for (Word y = 0; y < d.height; ++y) for (Word x = 0; x < d.width; ++x) {
        const size_t i = y * d.width + x;
        auto p = result.depth.data() + i * d.element;
        if (clear.depth) std::memcpy(p, &bits, d.element);
        else std::memcpy(p, src.depth.data() + indexed_depth_offset(d.width, d.element, x, y), d.element);
        if (d.stencil.bytes)
            result.stencil[i] = clear.stencil ? d.clear_stencil : src.stencil[indexed_depth_offset(d.width, 1, x, y)];
    }
    return result;
}

// Empty input/output planes mean no write. Returned full replacements retain
// tile padding. Validate the original snapshot again before publishing together.
inline IndexedDepthBytes indexed_depth_writeback(const IndexedDepthLayout& d, IndexedDepthSnapshot src,
        std::span<const uint8_t> depth, std::span<const uint8_t> stencil) {
    indexed_depth_detail::validate(d, src);
    IndexedDepthBytes out;
    auto store = [&](auto linear, auto tiled, auto& result, Word b, bool writable) {
        if (linear.empty()) return;
        if (!writable || tiled.empty() || linear.size() != size_t(d.width) * d.height * b)
            throw Error{"invalid_indexed_depth_write", 0};
        result.assign(tiled.begin(), tiled.end());
        for (Word y = 0; y < d.height; ++y) for (Word x = 0; x < d.width; ++x)
            std::memcpy(result.data() + indexed_depth_offset(d.width, b, x, y),
                        linear.data() + (y * d.width + x) * b, b);
    };
    store(depth, src.depth, out.depth, d.element, d.write_depth);
    store(stencil, src.stencil, out.stencil, 1, d.write_stencil);
    if (d.htile.bytes && (!depth.empty() || (d.stencil_keys && !stencil.empty()))) {
        out.htile.assign(src.htile.begin(), src.htile.end());
        for (size_t i = 0; i < out.htile.size(); i += 4) {
            Word word;
            std::memcpy(&word, out.htile.data() + i, 4);
            if (!depth.empty()) word = d.stencil_keys ? (word & 0x3f0u) | 0xfffff00fu : 0xfffc000fu;
            if (d.stencil_keys && !stencil.empty()) word |= 0x3f0;
            std::memcpy(out.htile.data() + i, &word, 4);
        }
    }
    return out;
}
} // namespace ps5::gpu
