#pragma once

namespace ps5::runtime::live_profile {
// Read the producer's allocation directly. Both sources use the same
// nearest-pixel mapping to the active extent and ignore guest alpha.
inline constexpr auto window_shader = R"(
#include <metal_stdlib>
using namespace metal;
vertex float4 screen(uint index [[vertex_id]]) {
    return float4(index == 1 ? 3 : -1, index == 2 ? 3 : -1, 0, 1);
}
inline uint2 sourcePixel(float4 p, uint4 dims) {
    return min(uint2(p.xy * float2(dims.xy) / float2(dims.zw)), dims.xy - 1);
}
fragment float4 show(float4 p [[position]], device const uchar4* pixels [[buffer(0)]],
                     constant uint4& dims [[buffer(1)]]) {
    uint2 xy = sourcePixel(p, dims);
    return float4(float3(pixels[xy.y * dims.x + xy.x].rgb) / 255.0, 1.0);
}
fragment float4 showTexture(float4 p [[position]], texture2d<float, access::read> image [[texture(0)]],
                            constant uint4& dims [[buffer(1)]]) {
    // The BGRA8Unorm view already returns logical RGBA components.
    return float4(image.read(sourcePixel(p, dims)).rgb, 1.0);
}
)";
}
