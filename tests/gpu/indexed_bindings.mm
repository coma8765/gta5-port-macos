#import <Foundation/Foundation.h>
#include "indexed_bindings.hpp"
#include "../../experiments/live/scoped_indexed_bindings.hpp"
#include <iostream>

using namespace ps5::gpu;
using namespace ps5::runtime::live_profile;

namespace {
constexpr char source[] = R"msl(
#include <metal_stdlib>
using namespace metal;
struct Input { float4 xy [[attribute(2)]]; float4 offset [[attribute(3)]]; };
vertex float4 vs(Input in [[stage_in]], uint id [[vertex_id]], uint instance [[instance_id]]) {
    bool valid = id >= 2 && id <= 4 && instance == 1 && in.offset.x == 1;
    return float4(in.xy.xy,valid ? 0.0f : 2.0f,1);
}
fragment float4 ps(constant uint *push [[buffer(0)]], device const float4 *colors [[buffer(1)]],
                   constant uint *sizes [[buffer(25)]], texture2d<float> image [[texture(3)]],
                   sampler s [[sampler(2)]]) {
    if (sizes[1] != 32 || push[2] != 2) return float4(0);
    return colors[1]*image.sample(s,float2(0.5f,2.0f));
}
)msl";

using Words = std::vector<Word>;
struct Fixture {
    SubmissionCapture capture{Origin::generated,1,2};
    IndexedPassBindings bindings{.draw=5,.index={.base=0x9000,.address=0x9002,.bytes=6,
        .capacity=4,.first=1,.count=3,.width=2,.instances=2},.uc={{0x242,4},{0x24a,2}}};
    CompiledDraw draw{1,2,5,2,3};
    std::vector<uint8_t> tiles = std::vector<uint8_t>(65536);
    std::function<IndexedSampleView(const CompiledDraw&)> bind_dcc_sample;
    struct Memory {
        const SubmissionCapture& capture;
        bool stale{};
        void read_ordered_image(Address a, std::span<uint8_t> data) const {
            for (const auto& r : capture.resources)
                if (a >= r.address && a+data.size() <= r.address+r.bytes.size()) {
                    std::memcpy(data.data(),r.bytes.data()+(a-r.address),data.size());
                    if (stale) data.front() ^= 1;
                    return;
                }
            throw std::runtime_error("out of range");
        }
    } memory{capture};

    void add(Word address, const Words& words) {
        auto& r = capture.resources.emplace_back(address,std::vector<uint8_t>(words.size()*4));
        std::memcpy(r.bytes.data(),words.data(),r.bytes.size());
    }
    void stage(Word header, Word code, bool vertex, const Words& users) {
        const Word slot = vertex ? 0xc8 : 8, first = vertex ? 0x8c : 12;
        Words h(56);
        h[0]=0x34333231; h[1]=0x18; h[2]=header+128; h[4]=code; h[8]=header+96;
        h[16]=h.size()*4; h[17]=8; h[22]=(vertex?2:1)<<16; h[23]=2;
        h[24]=slot; h[25]=code>>8; h[26]=slot+1; h[32]=header+184; h[43]=11;
        std::fill_n(h.begin()+46,6,UINT32_MAX);
        if (vertex) {
            h[50]=0xffff0000; h[51]=2; h[12]=header+208; h[20]=2; h[52]=0x00020902; h[53]=0x00020b03;
        } else {
            h[34]=header+208; h[38]=header+212;
            h[43]|=2<<16; h[44]=1<<16; h[52]=0x48000; h[53]=12;
        }
        add(header,h);
        add(code,{0xbf800000,0xbf810000});
        bindings.sh[slot]=code>>8;
        bindings.sh[slot+1]=0;
        bindings.sh[first-1]=Word(users.size()*2);
        for (Word i=0;i<users.size();++i) bindings.sh[first+i]=users[i];
    }
    Fixture() {
        const Words users{0xa000,16<<16,2,0x4dfac,0x100,0x43200000,0,0x91b00fac,
                          0,0x700000,0x6b0000,2,0x92,0xfff000,0x06500000,0};
        stage(0x2000,0x3000,true,{0x6000,0,0x8000,0});
        stage(0x4000,0x5000,false,users);
        add(0x6000,{0x7000,16<<16,5,0x5204,0x6800,8<<16,2,0x4022c});
        add(0x6800,{0,0,0x3f800000,0});
        Words vertices(20);
        const float triangle[]{-1,-1,3,-1,-1,3};
        for (unsigned i=0;i<3;++i) std::memcpy(&vertices[9+4*i],triangle+2*i,8);
        add(0x7000,vertices);
        add(0x8000,{0,0,(4<<14)|(64<<7)|(1<<5),(1<<26)|1});
        add(0x9000,{0x0000ffff,0x00010002});
        add(0xa000,{0,0,0,0,0x3f800000,0,0,0x3f800000});
        draw.vertex={.stage=CompiledStage::vertex,.guest_entry=0x3000,.runtime_abi=14,
            .vertex_attributes={{2,4,0,2,{0x7004,16<<16,5,0x4022c}},
                                {3,4,1,2,{0x6800,8<<16,2,0x4022c}}}};
        using K = CompiledBindingKind;
        using R = CompiledBindingRole;
        draw.fragment={.stage=CompiledStage::fragment,.guest_entry=0x5000,.runtime_abi=14,
            .bindings={{0,65,K::storage_buffer,R::guest_buffers,1,false,{0xa000,16<<16,2,0},{16},{0},{false},{false}},
                {0,68,K::sampled_image,R::guest_images,1,true,{users.begin()+4,users.begin()+12},{},{},{},{},{1},1},
                {0,122,K::sampler,R::guest_samplers,1,true,{users.begin()+12,users.end()}}},
            .push_constants=std::vector<uint8_t>(68),.memory_offset_dword=16,.shader_data_dwords=17};
        std::memcpy(draw.fragment.push_constants.data(),users.data(),64);
        for (Word i=0;i<16;++i) draw.fragment.shader_data_user_words.push_back(i);
        const Word pixels[]{0xffffffff,0xc0000000};
        std::memcpy(tiles.data(),pixels,8);
        bind_dcc_sample = [this](const CompiledDraw&) {
            return IndexedSampleView{rgb10a2_dcc_layout(0x10000,0x20000,2,1),tiles};
        };
    }
};

void reject(std::string_view reason, auto run) {
    try { run(); }
    catch (const Error& error) { if (reason == error.reason) return; throw; }
    throw std::runtime_error("accepted invalid binding");
}
void check(id<MTLCommandQueue> queue, id<MTLLibrary> library) {
    Fixture f;
    auto vs = @{@"entry_point":@"vs",@"inputs":@[
        @{@"location":@2,@"scalar":@"float",@"width":@32,@"components":@4},
        @{@"location":@3,@"scalar":@"float",@"width":@32,@"components":@4}],
        @"resources":@[],@"push_constant":NSNull.null,@"buffer_size_table_index":NSNull.null};
    NSMutableDictionary* ps = [@{@"entry_point":@"ps",@"buffer_size_table_index":@25,
        @"push_constant":@{@"metal_index":@0,@"declared_bytes":@128,@"dwords":@32,@"active_member_ranges":@1},
        @"resources":@[
          @{@"set":@0,@"binding":@65,@"count":@1,@"metal_index":@1,@"type":@"storage_buffer",@"needs_byte_size":@YES},
          @{@"set":@0,@"binding":@68,@"count":@1,@"metal_index":@3,@"type":@"sampled_image",@"needs_byte_size":@NO,
            @"shape":@"2d",@"sample_scalar":@"float"},
          @{@"set":@0,@"binding":@122,@"count":@1,@"metal_index":@2,@"type":@"sampler",@"needs_byte_size":@NO}],
        @"outputs":@[@{@"location":@0,@"scalar":@"float",@"width":@32,@"components":@4}]} mutableCopy];
    IndexedBatchItem item{[library newFunctionWithName:@"vs"],[library newFunctionWithName:@"ps"],nil,
        ps,15,15,4,0,{0,0,64,4,0,0,64,4}};
    IndexedAttachment target{IndexedAttachmentFormat::bgra8_linear,{0x30000,1024},{},64,4,256};
    const std::vector<uint8_t> initial(1024,123);
    auto run = [&] { return replay_bound_indexed_batch(queue,target,initial,item,vs,indexed_binding_inputs(f,f.draw)); };
    const auto result = run();
    for (size_t i=0;i<result.size();i+=4)
        if (result[i] || result[i+1] || (result[i+2]!=127 && result[i+2]!=128) || result[i+3]!=255)
            throw std::runtime_error("wrong sampled color or constant");
    f.memory.stale = true;
    reject("changed_indexed_binding",run);
    f.memory.stale = false;
    f.bindings.uc[0x24a] = f.draw.first_vertex = 3;
    reject("invalid_indexed_vertex_extent",run);
    f.bindings.uc[0x24a] = f.draw.first_vertex = 2;
    f.bindings.index.instances = 3;
    reject("invalid_indexed_vertex_extent",run);
    f.bindings.index.instances = 2;
    auto inputs = indexed_binding_inputs(f,f.draw);
    inputs.packet.width = 4;
    inputs.packet.bytes = 12;
    inputs.packet.address = inputs.packet.base+4;
    inputs.read = [](Address, std::span<uint8_t> bytes) { std::ranges::fill(bytes,255); };
    reject("indexed_vertex_overflow",[&] { indexed_resources::Resolver(inputs).resolve(); });
    auto& attr = f.draw.vertex.vertex_attributes.front();
    attr.guest_descriptor[0]++;
    reject("indexed_attribute_mismatch",run);
    attr.guest_descriptor[0]--;
    auto& b = f.draw.fragment.bindings;
    b[0].buffer_written[0]=true;
    reject("indexed_storage_write",run);
    b[0].buffer_written[0]=false;
    b[0].buffer_atomic[0]=true;
    reject("indexed_storage_write",run);
    b[0].buffer_atomic[0]=false;
    b[0].buffer_read_bound[0]=32;
    reject("invalid_indexed_storage_extent",run);
    b[0].buffer_read_bound[0]=0;
    b[0].buffer_extent[0]=36;
    reject("invalid_indexed_storage_extent",run);
    b[0].buffer_extent[0]=16;
    b[2].guest_descriptor[2]++;
    reject("indexed_descriptor_mismatch",run);
    b[2].guest_descriptor[2]--;
    b[1].image_samplers.front()=0;
    reject("invalid_indexed_sample",run);
    b[1].image_samplers.front()=1;
    f.draw.fragment.push_constants.back()=1;
    reject("unsupported_indexed_memory_offset",run);
    f.draw.fragment.push_constants.back()=0;
    f.tiles.pop_back();
    reject("indexed_sample_mismatch",run);
    f.tiles.push_back(0);
    ps[@"buffer_size_table_index"]=@9;
    reject("invalid_indexed_size_table",run);
}
}
int main() try {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device.hasUnifiedMemory) return 77;
        NSError* error = nil;
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source] options:nil error:&error];
        if (!library) { NSLog(@"%@",error); return 1; }
        check([device newCommandQueue],library);
    }
    return 0;
} catch (const Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
}
