#pragma once
#include "gpu/commands.hpp"
#include <algorithm>
#include <bit>
#include <cmath>

namespace ps5::gpu {
// GFX1010 wave64 straight-line UV arithmetic. References are one-based,
// zero denotes an absent argument. Only compares produce predicates, and
// only select may consume one. Each definition keeps its guest word offset.
enum class FloatOp {
    u, v, width, height, phase, constant, reciprocal, negative, absolute,
    add, subtract, multiply, maximum, mad, ceil, floor, fraction, greater, select,
    minimum, saturate, sampled_alpha, channel, fmac, less, truncate, round_even
};

struct FloatNode {
    FloatOp op;
    Word a, b, c, bits;
    std::size_t offset;
};

namespace graph_detail {
// GFX10 VOP1 e32 VGPR forms. SDWA and reciprocal have profile-specific checks.
inline FloatOp rounding_op(Word opcode, Word src, std::size_t at, const char* reason) {
    using enum FloatOp;
    constexpr FloatOp ops[]{fraction, truncate, ceil, round_even, floor};
    if (src < 256 || opcode < 0x20 || opcode > 0x24) throw Error{reason, at};
    return ops[opcode - 0x20];
}

// Inputs are prevalidated. Only a typed decoder builds the ordered graph.
// Widen both paths of a select and reserve binary32 exponent headroom.
inline void validate(std::span<const FloatNode> graph, std::array<float,3> parameters,
                     std::array<float,2> max_abs_uv, std::array<float,4> color,
                     const char* reason) {
    using enum FloatOp;
    struct Range { double lo, hi; };
    auto exact = [](double x) { return Range{x,x}; };
    auto negate = [](Range x) { return Range{-x.hi,-x.lo}; };
    auto product = [](Range x, Range y, bool square) {
        auto ends = std::minmax({x.lo*y.lo,x.lo*y.hi,x.hi*y.lo,x.hi*y.hi});
        if (square && x.lo <= 0 && x.hi >= 0) ends.first = 0;
        return Range{ends.first, ends.second};
    };
    // Rounding a finite binary32 operation is monotonic in its exact
    // result. Include zero when a subnormal could be flushed.
    auto rounded = [=](Range x, std::size_t offset) {
        if (!(x.lo >= -0x1p120 && x.hi <= 0x1p120))
            throw Error{reason, offset, 0, 0, "fragment"};
        const float lo = float(x.lo), hi = float(x.hi);
        return Range{lo > 0 && !std::isnormal(lo) ? 0 : lo,
                     hi < 0 && !std::isnormal(hi) ? 0 : hi};
    };
    std::vector<Range> bounds{{0,0}};
    for (const auto& n : graph) {
        const auto x = bounds[n.a], y = bounds[n.b], z = bounds[n.c];
        Range r{};
        switch (n.op) {
        case u: case v: {
            const double limit = max_abs_uv[n.op == v];
            r = {-limit, limit};
            break;
        }
        case width: case height: r = exact(parameters[n.op == height]); break;
        case phase: r = exact(parameters[2]); break;
        case constant: r = exact(std::bit_cast<float>(n.bits)); break;
        case reciprocal: {
            const float inv = 1.0f / float(x.lo);
            r = {std::nextafter(inv,0.0f), std::nextafter(inv,INFINITY)};
            break;
        }
        case negative: r = negate(x); break;
        case absolute:
            r = x.lo >= 0 ? x : x.hi <= 0 ? negate(x) : Range{0,std::max(-x.lo,x.hi)};
            break;
        case add: r = {x.lo+y.lo, x.hi+y.hi}; break;
        case subtract: r = {x.lo-y.hi, x.hi-y.lo}; break;
        case multiply: r = product(x,y,n.a==n.b); break;
        case mad: {
            auto m = rounded(product(x,y,n.a==n.b), n.offset);
            r = {m.lo+z.lo, m.hi+z.hi};
            break;
        }
        case maximum: r = {std::max(x.lo,y.lo), std::max(x.hi,y.hi)}; break;
        case select: r = {std::min(y.lo,z.lo), std::max(y.hi,z.hi)}; break;
        case truncate: r = {std::trunc(x.lo),std::trunc(x.hi)}; break;
        // Enclose either tie direction independently of host rounding mode.
        case round_even: r = {std::floor(x.lo),std::ceil(x.hi)}; break;
        case ceil: r = {std::ceil(x.lo),std::ceil(x.hi)}; break;
        case floor: r = {std::floor(x.lo),std::floor(x.hi)}; break;
        case channel: r = exact(color[n.bits]); break;
        case minimum: r = {std::min(x.lo,y.lo), std::min(x.hi,y.hi)}; break;
        case fmac: {
            // Bound the single-rounded result, including cancellation.
            auto eval = [](double i, double j, double k) {
                return std::fma(float(i),float(j),float(k));
            };
            r = {std::min({eval(x.lo,y.lo,z.lo),eval(x.lo,y.hi,z.lo),
                           eval(x.hi,y.lo,z.lo),eval(x.hi,y.hi,z.lo)}),
                 std::max({eval(x.lo,y.lo,z.hi),eval(x.lo,y.hi,z.hi),
                           eval(x.hi,y.lo,z.hi),eval(x.hi,y.hi,z.hi)})};
            break;
        }
        case saturate: case sampled_alpha: case less:
        case fraction: case greater: r = {0,1}; break;
        }
        bounds.push_back(rounded(r, n.offset));
    }
}
}
}
