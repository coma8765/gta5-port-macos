#import <Foundation/Foundation.h>
#include "indexed_batch.hpp"
#include "gpu/guest_surface_write.hpp"
#include <iostream>

using namespace ps5::gpu;
namespace {
constexpr char source[] = R"msl(
#include <metal_stdlib>
using namespace metal;
vertex float4 vs(uint i [[vertex_id]]) {
    constexpr float2 p[] = {float2(-1,-1),float2(3,-1),float2(-1,3)};
    return float4(p[i],0,1);
}
fragment float4 one(constant float4& c [[buffer(0)]]) { return c; }
struct Exports {
    float4 a [[color(0)]], b [[color(1)]], c [[color(2)]],
           d [[color(3)]], e [[color(4)]], f [[color(5)]];
};
fragment Exports six(constant float4& c [[buffer(0)]]) {
    return {c,float4(0),float4(1),float4(0),float4(1),float4(0)};
}
)msl";

void check(id<MTLCommandQueue> queue, id<MTLLibrary> library, bool tiled, bool rg=false) {
    const Word w = tiled ? 133 : 64, h = 15;
    const IndexedAttachment a = tiled ?
        IndexedAttachment{IndexedAttachmentFormat::rgb10a2_dcc,{65536,131072},{262144,4096},w,h,w*4} :
        IndexedAttachment{rg ? IndexedAttachmentFormat::rg16_float_linear : IndexedAttachmentFormat::bgra8_linear,{65536,w*h*4},{},w,h,w*4};
    std::vector<uint8_t> initial(a.color.bytes);
    for (size_t i = 0; i < initial.size(); ++i) initial[i] = uint8_t(i*17 + i/257);
    const auto original = initial;
    auto outputs = [NSMutableArray array];
    for (unsigned i = 0; i < (tiled ? 1 : 6); ++i)
        [outputs addObject:@{@"location":@(i),@"components":@4,@"width":@32,@"scalar":@"float"}];
    NSString* name = tiled ? @"one" : @"six";
    const Word indices[]{0,1,2};
    const uint16_t small[]{0,1,2};
    auto bytes = [](const auto& data) {
        return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(data),sizeof(data));
    };
    unsigned bound = 0;
    float color[]{1,0,0,1};
    IndexedBatchItem draw{[library newFunctionWithName:@"vs"],[library newFunctionWithName:name],nil,
        @{@"entry_point":name,@"outputs":outputs},15,tiled ? 15u : 0xffffffu,tiled ? 4u : 0x454444u,
        0x20010001,{0,0,double(w),double(h),2,3,w-3,h-4},false,false,
        tiled ? bytes(small) : bytes(indices),tiled ? 2u : 4u,1,0,[&](id<MTLRenderCommandEncoder> encoder) {
            ++bound;
            [encoder setFragmentBytes:color length:sizeof(color) atIndex:0];
        }};
    auto run = [&] { return replay_indexed_batch(queue,a,initial,{&draw,1}); };
    auto reject = [&](std::string_view reason, auto invoke) {
        try { invoke(); }
        catch (const Error& e) { if (!bound && reason == e.reason) return; throw; }
        throw std::runtime_error("invalid draw accepted");
    };
    reject("expected_single_indexed_draw",[&] { replay_indexed_batch(queue,a,initial,{}); });
    const std::array pair{draw,draw};
    reject("expected_single_indexed_draw",[&] { replay_indexed_batch(queue,a,initial,pair); });
    draw.raster.scissor_width = w;
    reject("invalid_indexed_geometry",run);
    draw.raster.scissor_width = w-3;
    draw.target_mask = 255;
    reject("unsupported_indexed_outputs",run);
    draw.target_mask = rg ? 1 : 3;
    reject("unsupported_indexed_outputs",run);
    draw.target_mask = rg ? 3 : 15;
    if (!tiled) {
        id last = outputs.lastObject;
        [outputs removeLastObject];
        reject("mismatched_indexed_exports",run);
        [outputs addObject:outputs.firstObject];
        reject("invalid_indexed_export",run);
        [outputs removeLastObject];
        [outputs addObject:@{@"location":@5,@"components":@3,@"width":@32,@"scalar":@"float"}];
        reject("invalid_indexed_export",run);
        [outputs removeLastObject];
        [outputs addObject:last];
        draw.export_formats ^= 0x400000;
        reject("invalid_indexed_export",run);
        draw.export_formats ^= 0x400000;
    }
    initial.pop_back();
    reject("invalid_indexed_plane",run);
    initial.push_back(original.back());
    auto result = run();
    auto expected = original;
    for (Word y = 3; y < h-1; ++y)
        for (Word x = 2; x < w-1; ++x) {
            const auto offset = tiled ? guest_surface_offset(rgba_tiles(65536,w,h),x,y) : (y*w+x)*4;
            const Word red = tiled ? 0xc00003ffu : rg ? 0x00003c00u : 0xffff0000u;
            std::memcpy(expected.data()+offset,&red,4);
        }
    if (bound != 1 || result != expected || initial != original)
        throw std::runtime_error("wrong indexed color, padding or load");

    // Model the next journal load. One pixel changes, the preceding
    // pass and the original allocation's padding must both survive.
    initial = result;
    draw.target_mask = 15;
    color[0] = 0;
    color[1] = 1;
    draw.raster.scissor_width = draw.raster.scissor_height = 1;
    const Word green = tiled ? 0xc00ffc00u : rg ? 0x3c000000u : 0xff00ff00u;
    const auto offset = tiled ? guest_surface_offset(rgba_tiles(65536,w,h),2,3) : (3*w+2)*4;
    std::memcpy(expected.data()+offset,&green,4);
    if (run() != expected || initial != result || bound != 2)
        throw std::runtime_error("lost preceding pass");
}
}

int main() try {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device.hasUnifiedMemory) return 77;
        auto queue = [device newCommandQueue];
        NSError* error = nil;
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source] options:nil error:&error];
        if (!library) { NSLog(@"%@",error); return 1; }
        check(queue,library,true);
        check(queue,library,false);
        check(queue,library,false,true);
    }
    return 0;
} catch (const Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
}
