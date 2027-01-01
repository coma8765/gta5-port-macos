#include <metal_stdlib>
using namespace metal;
struct ArchivePixelIn {
    float4 attr0 [[user(locn0), center_perspective]];
};
struct ArchivePixelOut {
    float4 color0 [[color(0)]];
};
fragment ArchivePixelOut archive_pixel(ArchivePixelIn in [[stage_in]], texture2d<float> image0 [[texture(0)]], sampler state0 [[sampler(0)]], texture2d<float> image1 [[texture(1)]], sampler state1 [[sampler(1)]]) {
    #pragma clang fp contract(off)
    ArchivePixelOut out;
    float4 texel20 = image0.sample(state0, float2(as_type<float>(as_type<uint>(in.attr0.x)), as_type<float>(as_type<uint>(in.attr0.y))), level(0.0f));
    float4 texel28 = image1.sample(state1, float2(as_type<float>(as_type<uint>(in.attr0.x)), as_type<float>(as_type<uint>(in.attr0.y))), level(0.0f));
    uint r40 = as_type<uint>(as_type<float>(as_type<uint>(texel28.x)) * as_type<float>(as_type<uint>(texel20.x)));
    uint r44 = as_type<uint>(as_type<float>(as_type<uint>(texel28.x)) * as_type<float>(as_type<uint>(texel20.y)));
    uint r48 = as_type<uint>(as_type<float>(as_type<uint>(texel28.x)) * as_type<float>(as_type<uint>(texel20.z)));
    out.color0 = as_type<float4>(uint4(r40, r44, r48, as_type<uint>(texel20.w)));
    return out;
}
