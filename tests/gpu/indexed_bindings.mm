#import <Foundation/Foundation.h>
#include "indexed_bindings.hpp"
#include "gpu/guest_surface_write.hpp"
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
fragment float4 solid() { return float4(1,0,0,1); }
fragment float4 ps(constant uint *push [[buffer(0)]], device const float4 *colors [[buffer(1)]],
                   constant uint *sizes [[buffer(25)]], texture2d<float> image [[texture(3)]],
                   sampler s [[sampler(2)]]) {
    if (sizes[1] != 32 || push[2] != 2) return float4(0);
    return colors[1]*image.sample(s,float2(0.5f,2.0f));
}
fragment float4 lookup(constant uint *push [[buffer(0)]], device const float4 *colors [[buffer(1)]],
                       constant uint *sizes [[buffer(25)]], array<texture2d<float>,2> images [[texture(3)]],
                       texture2d_array<float> volume [[texture(7)]], array<sampler,3> samplers [[sampler(2)]]) {
    uint layer=uint(round(images[0].read(uint2(1,1)).r*255));
    float2 uv=float2(0.5);
    if (push[28]!=0xc000 || sizes[1]!=32 || layer>=volume.get_array_size()) return float4(0);
    float4 color=volume.sample(samplers[0],uv,layer);
    return float4(color.r,images[1].sample(samplers[1],uv).g,images[1].sample(samplers[2],uv).b,colors[1].a);
}
fragment float4 compressed3(constant uint *push [[buffer(0)]], device const float4 *colors [[buffer(1)]],
                         constant uint *sizes [[buffer(25)]], array<texture2d<float>,3> images [[texture(3)]],
                         array<sampler,3> samplers [[sampler(2)]]) {
    if (push[28]!=0xc000 || sizes[1]!=32) return float4(0);
    for (uint l=0; l<8; ++l) {
        float4 a=images[0].read(uint2(0),l);
        float4 b=images[1].read(uint2(0),l);
        float4 c=images[2].read(uint2(0),l);
        if (a[l%3]!=1 || b[(l+1)%3]!=1 || c[(l+2)%3]!=1) return float4(0);
    }
    // An intermediate red endpoint distinguishes sRGB from unorm.
    float red=images[0].read(uint2(4,0),0).r;
    if (red<0.21 || red>0.25) return float4(0);
    float2 uv=float2(.5);
    return float4(images[0].sample(samplers[0],uv,level(7)).g,
                  images[1].sample(samplers[1],uv,level(7)).b,
                  images[2].sample(samplers[2],uv,level(7)).r,colors[1].a);
}
fragment float4 nearest3(constant uint *push [[buffer(0)]], device const float4 *colors [[buffer(1)]],
                         constant uint *sizes [[buffer(25)]], array<texture2d<float>,3> images [[texture(3)]],
                         array<sampler,3> samplers [[sampler(2)]]) {
    float2 uv = float2(0.5);
    if (push[28]!=0xc000 || sizes[1]!=32) return float4(0);
    return float4(images[0].sample(samplers[0],uv).rg,images[1].sample(samplers[1],uv).r,
                  images[2].sample(samplers[2],uv).g*colors[1].a);
}
fragment float4 ps_bgra(constant uint *push [[buffer(0)]], device const float4 *uv [[buffer(1)]],
                       device const float4 *params [[buffer(2)]], constant uint *sizes [[buffer(25)]],
                       texture2d<float> image [[texture(0)]], sampler s [[sampler(0)]]) {
    if (sizes[1] != 16 || sizes[2] != 32 || push[10] != 2) return float4(0);
    return image.sample(s,uv[0].xy,bias(params[1].x));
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
        Address stale_padding{};
        mutable std::vector<Address> reads;
        void stream_array(Word slot,const std::array<Word,8>& image,auto&& upload) const {
            if (slot!=8 || image[0]!=0x400) throw std::runtime_error("wrong streamed image slot");
            for (Word i=0; i<2; ++i) {
                const Word width=1+(image[1]>>30);
                const Word packed[]{i ? 1023u : 0u,0u};
                upload(i,0,0,width,1,{reinterpret_cast<const uint8_t*>(packed),4*width});
            }
        }
        std::vector<uint8_t> read_rg16(Word slot, const std::array<Word,8>& image) const {
            if (slot!=0 || image[0]!=0x400) throw std::runtime_error("wrong ordered RG16 slot");
            std::vector<uint8_t> bytes(65536);
            for (size_t i=0;i<bytes.size();i+=4) {
                Word pixel=0x38003c00; // (1, 0.5)
                std::memcpy(bytes.data()+i,&pixel,4);
            }
            return bytes;
        }
        void read_ordered_image(Address a, std::span<uint8_t> data) const {
            for (const auto& r : capture.resources)
                if (a >= r.address && a+data.size() <= r.address+r.bytes.size()) {
                    std::memcpy(data.data(),r.bytes.data()+(a-r.address),data.size());
                    reads.push_back(a);
                    if (stale) data.front() ^= 1;
                    if (a == stale_padding) data.back() ^= 1;
                    return;
                }
            throw std::runtime_error("out of range");
        }
    } memory{capture};

    void add(Word address, const Words& words) {
        auto& r = capture.resources.emplace_back(address,std::vector<uint8_t>(words.size()*4));
        std::memcpy(r.bytes.data(),words.data(),r.bytes.size());
    }
    void stage(Word header, Word code, bool vertex, const Words& users, bool ordinary = false) {
        const Word slot = vertex ? 0xc8 : 8, first = vertex ? 0x8c : 12;
        Words h(56);
        h[0]=0x34333231; h[1]=0x18; h[2]=header+128; h[4]=code; h[8]=header+96;
        h[16]=h.size()*4; h[17]=8; h[22]=(vertex?2:1)<<16; h[23]=2;
        h[24]=slot; h[25]=code>>8; h[26]=slot+1; h[32]=header+184; h[43]=11;
        std::fill_n(h.begin()+46,6,UINT32_MAX);
        if (vertex) {
            h[50]=0xffff0000; h[51]=2; h[12]=header+208; h[20]=2; h[52]=0x00020902; h[53]=0x00020b03;
        } else if (ordinary) {
            h[34]=header+208; h[38]=header+216;
            h[43]|=3<<16; h[44]=1<<16; h[52]=0x80080000; h[53]=0x8010; h[54]=12;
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
    void nearest_three() {
        for (auto& r : capture.resources) if (r.address==0x4000) {
            auto set = [&](size_t i, Word value) { std::memcpy(r.bytes.data()+4*i,&value,4); };
            set(38,0x4000+216);
            set(42,12);
            set(43,11|(4<<16));
            set(44,3<<16);
            set(48,0x001cffff);
            set(52,8<<16);
            set(53,16|(0x8028u<<16));
            set(54,24|(32<<16));
            set(55,36);
        }
        Words users{0x400,0xc1d00000,0x1fc01f,0x91b0022c,0,0x700000,0,0,
            0x100,56<<20,0,0x90100fac,0,0x700000,0,0,
            0x101,56<<20,0,0x90100fac,0,0x700000,0,0,
            0x92,0xfff000,0x05000000,0,0xc000,0};
        bindings.sh[11]=60;
        for (Word i=0;i<users.size();++i) bindings.sh[12+i]=users[i];
        auto& ps=draw.fragment;
        ps.bindings[1].count=3;
        ps.bindings[1].image_samplers={1,2,4};
        ps.bindings[1].guest_descriptor.assign(users.begin(),users.begin()+24);
        ps.bindings[2].count=3;
        ps.bindings[2].guest_descriptor.clear();
        for (int i=0;i<3;++i)
            ps.bindings[2].guest_descriptor.insert(ps.bindings[2].guest_descriptor.end(),users.begin()+24,users.begin()+28);
        ps.memory_offset_dword=30;
        ps.shader_data_dwords=31;
        ps.push_constants.resize(124);
        std::memcpy(ps.push_constants.data(),users.data(),120);
        for (Word i=16;i<30;++i) ps.shader_data_user_words.push_back(i);
        add(0xc000,{0x92,0xfff000,0x05000000,0,0x92,0xfff000,0x05000000,0,0xa000,16<<16,2,0x4dfac});
        add(0x10000,Words(64,0x40));
        add(0x10100,Words(64,0xc000));
    }
    void compressed_three() {
        nearest_three();
        Words users;
        constexpr Word sampler[] = {0x600,0xfff000,0x06f00000,0};
        for (Word i=0;i<3;++i)
            users.insert(users.end(),{0x400+0x100*i,0xcae00000,0x1fc01f,0x90970fac,0,0x700070,0,0});
        users.insert(users.end(),std::begin(sampler),std::end(sampler));
        for (Word i=0;i<users.size();++i) bindings.sh[12+i]=users[i];
        auto& ps=draw.fragment;
        std::memcpy(ps.push_constants.data(),users.data(),users.size()*4);
        ps.bindings[1].guest_descriptor.assign(users.begin(),users.begin()+24);
        for (Word i=0;i<3;++i)
            std::copy_n(sampler,4,ps.bindings[2].guest_descriptor.begin()+4*i);
        for (auto& r:capture.resources) if (r.address==0xc000)
            for (int i=0;i<2;++i) std::memcpy(r.bytes.data()+16*i,sampler,sizeof(sampler));
        // Every level starts at a different 256-byte-aligned tail offset.
        // Test the first 4x4 block of each level.
        constexpr Word blocks[] = {32768,16384,8192,4096,2048,1536,1280,1024};
        for (Word i=0;i<3;++i) {
            Words tile(65536/4);
            for (Word level=0;level<8;++level) {
                const Word color = ((i+level)%3==0 ? 0xf800 : (i+level)%3==1 ? 0x07e0 : 0x001f);
                const Word offset = blocks[level]/4;
                tile[offset] = 0xff;
                tile[offset+2] = color;
            }
            if (!i) tile[(blocks[0]+64)/4+2] = 0x8000;
            add(0x40000+i*65536,tile);
        }
    }
    void layered_lookup() {
        nearest_three();
        auto& ps=draw.fragment;
        Words users{0x100,0x40100000,0x4000,0x90500204,0,0x700000,0,0,
            0x400,50<<20,0,0xd0900fac,1,0x700000,0,0,
            0x110,130<<20,0,0x90100f2e,0,0x700000,0,0};
        for (Word i=0;i<users.size();++i) bindings.sh[12+i]=users[i];
        std::memcpy(ps.push_constants.data(),users.data(),96);
        auto& two=ps.bindings[1];
        two.count=2;
        two.image_samplers={0,6};
        two.guest_descriptor.assign(users.begin(),users.begin()+8);
        two.guest_descriptor.insert(two.guest_descriptor.end(),users.begin()+16,users.end());
        ps.bindings.push_back({0,69,CompiledBindingKind::sampled_image,CompiledBindingRole::guest_images,1,true,
                               {users.begin()+8,users.begin()+16},{},{},{},{},{1},2});
        std::erase_if(capture.resources,[](const auto& r){return r.address>=0x10000;});
        Words lookup(1024);
        lookup[4]=1<<8; // Standard4KB byte 17 at (1,1).
        add(0x10000,lookup);
        add(0x11000,Words(64,0x80ff));
    }
    void inline_filter() {
        // Same MSL and texture order, with two texels in each array
        // layer. The linear sample at 0.5 must now average the pair.
        auto& ps=draw.fragment;
        const Words code{0xb0040092,0x92058c8c,0xbe8603ff,0x05500000,0xbe870380,
                         0xf09c0f28,0x00220000,0xbf810000};
        for (auto& r : capture.resources) if (r.address==0x4000) {
            auto set=[&](size_t i, Word value){std::memcpy(r.bytes.data()+4*i,&value,4);};
            set(17,Word(code.size()*4));
            set(42,8);
            set(44,2<<16);
            set(53,16|(0x8024u<<16));
        }
        std::erase_if(capture.resources,[](const auto& r){return r.address==0x5000 || r.address==0xc000;});
        add(0x5000,code);
        add(0xc000,{0x92,0xfff000,0x05000000,0,0xa000,16<<16,2,0x4dfac});
        ps.indexed_sampler_sites=IndexedSamplerSites{0,1,2,4,5};
        ps.bindings[2].guest_descriptor[2]=0x05500000;
        const Word width=bindings.sh[12+9]=ps.bindings.back().guest_descriptor[1]|=1u<<30;
        std::memcpy(ps.push_constants.data()+9*4,&width,4);
    }
    void indirect_uv(bool sample=false) {
        // Move one V# and optionally the T# and S# into a table. Slots 16:17
        // now contain the table pointer, never the V# itself.
        for (auto& r : capture.resources) if (r.address==0x4000) {
            auto set = [&](size_t i, Word value) { std::memcpy(r.bytes.data()+4*i,&value,4); };
            set(42,sample?16:4);
            set(48,0x0010ffff);
            set(53,0x8020);
            if (sample) {
                set(52,0x80080028);
                set(54,36);
            }
        }
        const Word pointer[]{0xc000,0,0,0};
        for (Word i=0;i<4;++i) bindings.sh[12+16+i]=pointer[i];
        std::memcpy(draw.fragment.push_constants.data()+64,pointer,sizeof(pointer));
        Words table{0xb000,16<<16,1,0x4dfac};
        if (sample) {
            for (auto offset : {12u,0u}) {
                for (Word i=offset; i<offset+(offset?4:8); ++i) {
                    table.push_back(bindings.sh.at(12+i));
                    bindings.sh[12+i]=0;
                    std::memset(draw.fragment.push_constants.data()+4*i,0,4);
                }
            }
        }
        add(0xc000,table);
    }
    void bgra(bool srgb = false) {
        bind_dcc_sample = {};
        std::erase_if(capture.resources,[](const auto& r) { return r.address==0x4000 || r.address==0x5000; });
        const Words users{0x100,0xc0000000u | ((srgb ? 130u : 56u)<<20),0x20001,0x90900f2e,0,0x700000,0,0,
                          0xa000,16<<16,2,0x4dfac,0x612,0xfff000,0x06f00000,0,0xb000,16<<16,1,0x4dfac};
        stage(0x4000,0x5000,false,users,true);
        add(0xb000,{0x3f000000,0x3fc00000,0,0}); // (0.5,1.5) clamps to the last row.
        Words pixels(65536/4);
        // Standard64KB, 8x9. Texels (3,8) and (4,8) straddle two microtiles.
        pixels[67]=0x40ff0080;
        pixels[96]=0x40ffff80;
        add(0x10000,pixels);
        auto& ps = draw.fragment;
        // The shader uses UV then bias, in reverse order of the direct V#s.
        ps.bindings[0]={0,65,CompiledBindingKind::storage_buffer,CompiledBindingRole::guest_buffers,2,false,
                        {0xb000,16<<16,1,0,0xa000,16<<16,2,0},{16,32},{16,32},{false,false},{false,false}};
        ps.bindings[1].guest_descriptor.assign(users.begin(),users.begin()+8);
        ps.bindings[2].guest_descriptor.assign(users.begin()+12,users.begin()+16);
        ps.memory_offset_dword=20;
        ps.shader_data_dwords=21;
        ps.push_constants.resize(84);
        std::memcpy(ps.push_constants.data(),users.data(),80);
        for (Word i=16;i<20;++i) ps.shader_data_user_words.push_back(i);
    }
};

void reject(std::string_view reason, auto run) {
    try { run(); }
    catch (const Error& error) { if (reason == error.reason) return; throw; }
    throw std::runtime_error("accepted invalid binding");
}
void check_resources() {
    for (bool mip : {false,true}) {
        Fixture f;
        f.bgra();
        auto& ps=f.draw.fragment;
        auto bind=[&](Word slot,Word binding,Words descriptor) {
            ps.bindings[binding].guest_descriptor=descriptor;
            for (Word i=0;i<descriptor.size();++i) f.bindings.sh[12+slot+i]=descriptor[i];
            std::memcpy(ps.push_constants.data()+4*slot,descriptor.data(),4*descriptor.size());
        };
        bind(0,1,mip ? Words{0x100,0xc8200000,0x001fc01f,0x90970f2e,0,0x700070,0,0}
                     : Words{0x100,0x03800000,0,0x90100fac,0,0x700000,0,0});
        auto resolve=[&] { return indexed_resources::Resolver(indexed_binding_inputs(f,f.draw)).resolve(); };
        reject("invalid_indexed_sampler",resolve);
        bind(12,2,mip ? Words{0x600,0xfff000,0x06f00000,0} : Words{0x92,0xfff000,0x06500000,0});
        auto& tiles=f.capture.resources.back().bytes;
        tiles.resize(mip ? scoped_small_mip_bytes : 256);
        auto result=resolve();
        const auto& sample=std::get<IndexedDisplaySample>(result.sample);
        if (sample.width!=(mip ? 128 : 1) || sample.height!=sample.width || sample.tiles!=tiles)
            throw std::runtime_error("wrong display sample");
        tiles.pop_back();
        reject("missing_range",resolve);
    }
    {
        Fixture f;
        f.bgra();
        f.indirect_uv();
        auto run = [&] {
            auto inputs = indexed_binding_inputs(f,f.draw,IndexedBindingScope::independent);
            return indexed_resources::Resolver(inputs).resolve();
        };
        reject("invalid_indexed_binding_state",[&] { indexed_binding_inputs(f,f.draw); });
        auto bad = indexed_binding_inputs(f,f.draw,IndexedBindingScope::independent);
        bad.extended_table->layout.direct_samplers.set(0);
        reject("invalid_indexed_extended_table",[&] { indexed_resources::Resolver(bad).resolve(); });
        auto resources = run();
        if (resources.fragment.size()!=2 || resources.fragment.front().size()!=16)
            throw std::runtime_error("wrong extended storage binding");
        f.memory.stale_padding=0xc000;
        reject("changed_indexed_binding",run);
        f.memory.stale_padding=0;
        f.draw.fragment.push_constants[64]^=1;
        reject("indexed_push_user_mismatch",run);
        f.draw.fragment.push_constants[64]^=1;
        auto& table=f.capture.resources.back().bytes;
        table[0]^=4;
        reject("indexed_descriptor_mismatch",run);
        table[0]^=4;
        table.pop_back();
        reject("missing_indexed_extended_table",run);
    }
    {
        Fixture pair;
        auto inputs=indexed_binding_inputs(pair,pair.draw);
        auto& vs=pair.draw.vertex;
        auto& users=inputs.vertex.users;
        inputs.vertex.layout.direct_buffers.set(4);
        users.insert(users.end(),{0xa000,8<<16,4,0x4022c});
        vs.shader_data_user_words={4,5,6,7};
        vs.memory_offset_dword=4;
        vs.shader_data_dwords=5;
        vs.push_constants.resize(20);
        vs.bindings={{0,0,CompiledBindingKind::storage_buffer,CompiledBindingRole::guest_buffers,
                      1,false,{0xa000,8<<16,4,0x4022c},{8},{0},{false},{false}}};
        auto run=[&] {
            std::memcpy(vs.push_constants.data(),users.data()+4,16);
            return indexed_resources::Resolver(inputs).resolve();
        };
        auto data=run();
        if (data.vertex.size()!=1 || data.vertex[0].size()!=32 || data.vertex[0][30]!=0x80)
            throw std::runtime_error("incomplete dynamic vertex buffer");
        auto& b=vs.bindings.front();
        b.buffer_atomic[0]=true;
        reject("indexed_storage_write",run);
        b.buffer_atomic[0]=false;
        b.buffer_extent[0]=36;
        reject("invalid_indexed_storage_extent",run);
        b.buffer_extent[0]=8;
        users[5]=b.guest_descriptor[1]=4<<16;
        reject("invalid_indexed_storage_extent",run);
    }
    Fixture f;
    f.bgra();
    auto resolve = [&] {
        return indexed_resources::Resolver(indexed_binding_inputs(f,f.draw)).resolve();
    };
    const auto resources = resolve();
    const auto& sample = std::get<IndexedBgraSample>(resources.sample);
    const auto& view = sample.layout;
    if (f.memory.reads.size() < 3 || view.width != 8 || view.height != 9 || view.srgb || sample.tiles.size() != 65536 ||
        !std::ranges::equal(std::span(f.memory.reads).last(3),std::array<Address,3>{0xb000,0xa000,0x10000}) ||
        resources.fragment.size() != 2 || resources.fragment[0].size() != 16 || resources.fragment[1].size() != 32)
        throw std::runtime_error("wrong indexed resources");
    const auto pixels = unpack_indexed_bgra(view,sample.tiles);
    if (pixels.size() != 8*9*4 || pixels[67*4] != 128 || pixels[68*4+1] != 255 ||
        pixels[67*4+2] != 255 || pixels[68*4+3] != 64)
        throw std::runtime_error("wrong standard microtiles");

    reject("indexed_sample_mismatch",[&] { unpack_indexed_bgra(view,std::span(sample.tiles).first(65535)); });
    f.memory.stale_padding = 0x10000;
    reject("changed_indexed_binding",resolve);
    f.memory.stale_padding = 0;
    f.capture.resources.back().bytes.pop_back();
    reject("missing_range",resolve);
    f.capture.resources.back().bytes.push_back(0);
    f.add(0x1fffc,{0});
    reject("overlapping_snapshot",resolve);
    f.capture.resources.pop_back();
    auto inputs = indexed_binding_inputs(f,f.draw);
    inputs.fragment.layout.direct_samplers.set(24);
    reject("invalid_indexed_sample",[&] { indexed_resources::Resolver(inputs).resolve(); });
    // Change reflection, live SH and push data together. The descriptor
    // decoder must reject unsupported controls even when all three agree.
    auto change = [&](Word slot, Word value) {
        auto& ps = f.draw.fragment;
        ps.bindings[slot<8 ? 1 : 2].guest_descriptor[slot<8 ? slot : slot-12] = value;
        f.bindings.sh[12+slot] = value;
        std::memcpy(ps.push_constants.data()+4*slot,&value,4);
    };
    constexpr Word invalid_bits[]{1,0x100,0x1000,0x10000,1,1,1,1,0,0,0,0,1,1,1,1};
    for (Word slot = 0; slot < std::size(invalid_bits); ++slot) {
        if (!invalid_bits[slot]) continue;
        const auto saved = f.bindings.sh.at(12+slot);
        change(slot,saved ^ invalid_bits[slot]);
        reject(slot<8 ? "invalid_indexed_bgra" : "invalid_indexed_sampler",resolve);
        change(slot,saved);
    }
    change(2,0x0fffcfff); // Full padded image exceeds the shared read budget.
    reject("invalid_indexed_read",resolve);

    // The last row and column each extend one texel into another tile.
    change(1,56u<<20);
    change(2,(128u<<14)|32);
    auto& tiles = f.capture.resources.back().bytes;
    tiles.resize(4*65536);
    for (unsigned i=1;i<=3;++i) tiles[i*65536] = i;
    const auto padded = std::get<IndexedBgraSample>(resolve().sample);
    const auto rows = unpack_indexed_bgra(padded.layout,padded.tiles);
    if (padded.tiles.size()!=tiles.size() || rows.size()!=129*129*4 ||
        rows[128*4]!=1 || rows[128*129*4]!=2 || rows.back()!=0 || rows[rows.size()-4]!=3)
        throw std::runtime_error("wrong padded BGRA block pitch");
    change(0,0xffffff00);
    change(1,(56u<<20)|255);
    reject("invalid_indexed_bgra",resolve);
}

void check_retained_bounds(id<MTLCommandQueue> queue, id<MTLLibrary> library, NSDictionary* vs) {
    // Share one tiny instanced stream and a resource-free fragment. Each
    // packet writes a distinct pixel, including both sides of the window.
    Fixture f;
    f.draw.fragment = {.stage=CompiledStage::fragment,.guest_entry=0x5000,.runtime_abi=14};
    auto ps = @{@"entry_point":@"solid",@"resources":@[],@"push_constant":NSNull.null,
        @"buffer_size_table_index":NSNull.null,
        @"outputs":@[@{@"location":@0,@"scalar":@"float",@"width":@32,@"components":@4}]};
    IndexedBatchItem item{[library newFunctionWithName:@"vs"],[library newFunctionWithName:@"solid"],
                          nil,ps,15,15,4,0,{0,0,64,5,0,0,1,1}};
    const IndexedAttachment target{IndexedAttachmentFormat::bgra8_linear,{0x30000,1280},{},64,5,256};
    std::vector<uint8_t> seed(target.color.bytes);
    for (size_t i=0; i<seed.size(); ++i) seed[i] = uint8_t(17*i+9);
    const auto original = seed;
    std::vector<CompiledDraw> modules(257,f.draw);
    std::vector<RetainedIndexedDraw> batch;
    for (Word i=0; i<modules.size(); ++i) {
        f.bindings.draw = modules[i].packet_word_offset = 5+5*i;
        item.raster.left = i%64;
        item.raster.top = i/64;
        batch.push_back({target,item,vs,indexed_binding_inputs(f,modules[i])});
    }
    for (size_t count : {256,257}) {
        const auto actual = replay_retained_indexed_batch(queue,seed,std::span(batch).first(count));
        auto expected = original;
        for (size_t i=0; i<count; ++i) {
            const Word red = 0xffff0000;
            std::memcpy(expected.data()+4*i,&red,4);
        }
        if (actual != expected || seed != original)
            throw std::runtime_error("lost retained draw or changed untouched pixel");
    }
    // The first 256 draws have already been encoded by the time the
    // final binding fails. No partial result can replace the caller's bytes.
    auto run = [&] { return replay_retained_indexed_batch(queue,seed,batch); };
    batch.back().inputs.read = {};
    reject("invalid_indexed_read",run);
    if (seed != original) throw std::runtime_error("late failure modified input");

    // No uploads for over-budget work. Each draw fits the expanded index
    // limit alone, but the last one exhausts the submission budget.
    batch.front().inputs.read = {};
    batch.back().inputs.packet.instances = generic_vertex_budget/3;
    reject("indexed_batch_vertex_limit",run);
    // Repeated entries are intentional. The count guard must run before
    // any per-draw validation, resource access or command submission.
    const auto repeated = batch.front();
    batch.resize(4097,repeated);
    reject("indexed_batch_draw_limit",run);
}

void check(id<MTLCommandQueue> queue, id<MTLLibrary> library) {
    Fixture f;
    auto vs = @{@"entry_point":@"vs",@"inputs":@[
        @{@"location":@2,@"scalar":@"float",@"width":@32,@"components":@4},
        @{@"location":@3,@"scalar":@"float",@"width":@32,@"components":@4}],
        @"resources":@[],@"push_constant":NSNull.null,@"buffer_size_table_index":NSNull.null};
    check_retained_bounds(queue,library,vs);
    auto resources = [](NSNumber* buffers, NSNumber* texture, NSNumber* sampler) {
        return @[
          @{@"set":@0,@"binding":@65,@"count":buffers,@"metal_index":@1,@"type":@"storage_buffer",@"needs_byte_size":@YES},
          @{@"set":@0,@"binding":@68,@"count":@1,@"metal_index":texture,@"type":@"sampled_image",@"needs_byte_size":@NO,
            @"shape":@"2d",@"sample_scalar":@"float"},
          @{@"set":@0,@"binding":@122,@"count":@1,@"metal_index":sampler,@"type":@"sampler",@"needs_byte_size":@NO}];
    };
    NSMutableDictionary* ps = [@{@"entry_point":@"ps",@"buffer_size_table_index":@25,
        @"push_constant":@{@"metal_index":@0,@"declared_bytes":@128,@"dwords":@32,@"active_member_ranges":@1},
        @"resources":resources(@1,@3,@2),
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
    {
        // A lone Standard256 BGRA view must take the same sRGB path as
        // the second texture of a multi-image binding.
        Fixture single;
        auto& fragment=single.draw.fragment;
        const Words users{0x100,130<<20,0,0x90100f2e,0,0x700000,0,0,
                          0x92,0xfff000,0x05000000,0};
        for (Word i=0;i<users.size();++i) single.bindings.sh[16+i]=users[i];
        std::memcpy(fragment.push_constants.data()+16,users.data(),48);
        fragment.bindings[1].guest_descriptor.assign(users.begin(),users.begin()+8);
        fragment.bindings[2].guest_descriptor.assign(users.begin()+8,users.end());
        single.add(0x10000,Words(64,0xff8000ff));
        auto sample=[&] {
            return replay_bound_indexed_batch(queue,target,initial,item,vs,
                indexed_binding_inputs(single,single.draw,IndexedBindingScope::independent));
        };
        const auto pixels=sample();
        if (pixels.size()!=initial.size()) throw std::runtime_error("short sRGB output");
        for (size_t i=0;i<pixels.size();i+=4)
            if (pixels[i] || pixels[i+1] || std::abs(int(pixels[i+2])-55)>1 || pixels[i+3]!=255)
                throw std::runtime_error("wrong single sRGB sample");
        single.memory.stale_padding=0x10000;
        reject("changed_indexed_binding",sample);
    }
    // Each draw owns a different reflected shader and sampled view. Keep
    // the fixtures alive, but drain the temporary function/ABI pool before
    // encoding. The retained batch must hold the Objective-C objects.
    Fixture second;
    second.bgra();
    second.bindings.draw = second.draw.packet_word_offset = 11;
    for (bool tiled : {false,true}) {
        const IndexedAttachment attachment = tiled ?
            IndexedAttachment{IndexedAttachmentFormat::rgb10a2_dcc,{0x30000,65536},{0x40000,4096},64,4,256} :
            target;
        std::vector<uint8_t> seed(attachment.color.bytes);
        for (size_t i=0; i<seed.size(); ++i) seed[i] = uint8_t(19*i+7);
        const auto original = seed;
        std::array batch{
            RetainedIndexedDraw{attachment,item,vs,indexed_binding_inputs(f,f.draw)},
            RetainedIndexedDraw{attachment,item,vs,indexed_binding_inputs(second,second.draw)}};
        @autoreleasepool {
            NSMutableDictionary* abi = [ps mutableCopy];
            abi[@"entry_point"] = @"ps_bgra";
            abi[@"resources"] = resources(@2,@0,@0);
            batch[1].item.fragment_abi = abi;
            batch[1].item.fragment = [library newFunctionWithName:@"ps_bgra"];
        }
        batch[0].item.raster = {4,1,24,2,0,0,64,4};
        batch[1].item.blend_control = indexed_source_over;
        auto single = [&](const auto& d, const auto& bytes) {
            return replay_bound_indexed_batch(queue,d.target,bytes,d.item,d.vertex_abi,d.inputs);
        };
        auto retained = [&] { return replay_retained_indexed_batch(queue,seed,batch); };
        const auto first = single(batch[0],seed);
        for (Word left : {16u,36u}) {
            batch[1].item.raster = {double(left),1,24,2,0,0,64,4};
            const auto expected = single(batch[1],first);
            const auto actual = retained();
            if (actual != expected || seed != original || first == seed || actual == first)
                throw std::runtime_error("retained output differs from sequential replay");
            // Both viewports cover rows 1 and 2. Verify order in their
            // intersection and every untouched byte, including tile padding.
            auto reference = original;
            for (Word y=1; y<3; ++y) {
                for (Word x=4; x<left+24; ++x) {
                    const bool a = x<28, b = x>=left;
                    if (!a && !b) continue;
                    const auto at = tiled ? guest_surface_offset(rgba_tiles(0x30000,64,4),x,y) : 4*(64*y+x);
                    if (a && b && !std::memcmp(actual.data()+at,first.data()+at,4))
                        throw std::runtime_error("missing overlap");
                    std::memcpy(reference.data()+at,actual.data()+at,4);
                }
            }
            if (actual != reference) throw std::runtime_error("modified untouched attachment bytes");
        }
        // OrderedColorLayers submits its first draw separately. Put two
        // different resource sets into the next command buffer and ensure
        // both survive their per-draw autorelease pools until completion.
        Fixture third;
        third.bindings.draw = third.draw.packet_word_offset = 17;
        std::array group{batch[0],batch[1],
            RetainedIndexedDraw{attachment,item,vs,indexed_binding_inputs(third,third.draw)}};
        group[2].item.raster = {28,1,12,2,0,0,64,4};
        const auto expected = single(group[2],single(group[1],first));
        if (replay_retained_indexed_batch(queue,seed,group) != expected)
            throw std::runtime_error("lost in-flight indexed bindings");
        batch[1].target.color.address += 65536;
        reject("indexed_attachment_change",retained);
        batch[1].target = attachment;
        for (auto& draw : batch) draw.target.color.address = tiled ? 0x10000 : 0x9000;
        reject("indexed_batch_feedback",retained);
        for (auto& draw : batch) draw.target = attachment;
        second.draw.packet_word_offset = f.draw.packet_word_offset;
        reject("invalid_indexed_batch_order",retained);
        second.draw.packet_word_offset = 11;
        // The first command has completed privately when this read fails.
        second.memory.stale = true;
        reject("changed_indexed_binding",retained);
        second.memory.stale = false;
        if (seed != original) throw std::runtime_error("partial attachment escaped failed batch");
    }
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

    {
        Fixture multiple;
        multiple.nearest_three();
        NSMutableDictionary* abi = [ps mutableCopy];
        abi[@"entry_point"]=@"nearest3";
        abi[@"buffer_size_table_index"]=@25;
        NSMutableArray* rows=[resources(@1,@3,@2) mutableCopy];
        for (int i : {1,2}) {
            NSMutableDictionary* row=[rows[i] mutableCopy];
            row[@"count"]=@3;
            rows[i]=row;
        }
        abi[@"resources"]=rows;
        auto multi=item;
        multi.fragment=[library newFunctionWithName:@"nearest3"];
        multi.fragment_abi=abi;
        auto execute=[&] {
            return replay_bound_indexed_batch(queue,target,initial,multi,vs,
                indexed_binding_inputs(multiple,multiple.draw,IndexedBindingScope::independent));
        };
        const auto pixels=execute();
        if (pixels.size()!=initial.size()) throw std::runtime_error("short multi-texture output");
        for (size_t i=0;i<pixels.size();i+=4)
            if (pixels[i]!=64 || pixels[i+1]!=128 || pixels[i+2]!=255 || pixels[i+3]!=192)
                throw std::runtime_error("wrong ordered indexed image slots");
        multiple.memory.stale_padding=0x10100;
        reject("changed_indexed_binding",execute);
        multiple.memory.stale_padding=0;
        multiple.draw.fragment.bindings[1].image_samplers[2]=8;
        reject("invalid_indexed_sample",execute);
        multiple.draw.fragment.bindings[1].image_samplers[2]=4;
        multiple.draw.fragment.bindings[2].guest_descriptor[10]^=1;
        reject("indexed_descriptor_mismatch",execute);

        std::array<Word,8> tail{0x400,0xcae00003,0x1fc01f,0x90970fac,0,0x700070,0,0};
        const auto plane=indexed_bc3_tail(tail,5);
        if (plane.address!=((3ull<<40)|0x40000) || plane.bytes!=65536)
            throw std::runtime_error("wrong indexed BC3 allocation");
        for (size_t j=0; j<tail.size(); ++j) {
            auto bad=tail;
            bad[j]^=j==1 ? 1u<<20 : 1u;
            reject("invalid_indexed_bc3_tail",[&]{ (void)indexed_bc3_tail(bad,5); });
        }
        reject("invalid_indexed_bc3_tile",[] {
            const std::vector<uint8_t> short_tile(65535);
            indexed_bc3_levels(short_tile,5,[](auto...){throw std::runtime_error("short BC3 accepted");});
        });
        Fixture compressed;
        compressed.compressed_three();
        abi[@"entry_point"]=@"compressed3";
        multi.fragment=[library newFunctionWithName:@"compressed3"];
        auto render_bc3=[&] {
            return replay_bound_indexed_batch(queue,target,initial,multi,vs,
                indexed_binding_inputs(compressed,compressed.draw,IndexedBindingScope::independent));
        };
        const auto blocks=render_bc3();
        if (blocks.size()!=initial.size()) throw std::runtime_error("short BC3 output");
        for (size_t i=0;i<blocks.size();i+=4)
            if (blocks[i]!=255 || blocks[i+1]!=255 || blocks[i+2]!=255 || blocks[i+3]!=255)
                throw std::runtime_error("wrong indexed BC3 mip tail");
        compressed.memory.stale_padding=0x40000;
        reject("changed_indexed_binding",render_bc3);
        compressed.memory.stale_padding=0;
        compressed.draw.fragment.bindings[1].image_samplers[1]=1;
        reject("invalid_indexed_sample",render_bc3);
    }
    {
        Fixture f;
        f.layered_lookup();
        NSMutableDictionary* abi=[ps mutableCopy];
        abi[@"entry_point"]=@"lookup";
        abi[@"buffer_size_table_index"]=@25;
        NSMutableArray* rows=[resources(@1,@3,@2) mutableCopy];
        NSMutableDictionary* textures=[rows[1] mutableCopy];
        NSMutableDictionary* samplers=[rows[2] mutableCopy];
        textures[@"count"]=@2;
        samplers[@"count"]=@3;
        rows[1]=textures;
        rows[2]=samplers;
        NSMutableDictionary* array=[textures mutableCopy];
        array[@"binding"]=@69;
        array[@"metal_index"]=@7;
        array[@"shape"]=@"2d_array";
        array[@"count"]=@1;
        [rows addObject:array];
        abi[@"resources"]=rows;
        auto lookup=item;
        lookup.fragment=[library newFunctionWithName:@"lookup"];
        lookup.fragment_abi=abi;
        auto execute=[&] {
            return replay_bound_indexed_batch(queue,target,initial,lookup,vs,
                indexed_binding_inputs(f,f.draw,IndexedBindingScope::independent));
        };
        const auto pixels=execute();
        if (pixels.size()!=initial.size()) throw std::runtime_error("short array output");
        for (size_t i=0;i<pixels.size();i+=4)
            if (pixels[i]!=255 || std::abs(int(pixels[i+1])-55)>1 || pixels[i+2]!=255 || pixels[i+3]!=255)
                throw std::runtime_error("wrong indexed array layer or sRGB channels");
        array[@"metal_index"]=@4;
        reject("indexed_pair_slot_collision",execute);
        array[@"metal_index"]=@7;
        array[@"shape"]=@"2d";
        reject("invalid_indexed_metal_image",execute);
        array[@"shape"]=@"2d_array";
        f.draw.fragment.bindings.back().guest_descriptor[4]++;
        reject("indexed_descriptor_mismatch",execute);
        f.draw.fragment.bindings.back().guest_descriptor[4]--;
        f.inline_filter();
        const auto blended=execute();
        if (blended.size()!=initial.size()) throw std::runtime_error("short inline sampler output");
        for (size_t i=0;i<blended.size();i+=4)
            if (blended[i]!=255 || std::abs(int(blended[i+1])-55)>1 ||
                std::abs(int(blended[i+2])-128)>1 || blended[i+3]!=255)
                throw std::runtime_error("wrong verified inline sampler");
        auto& ps=f.draw.fragment;
        ps.bindings[2].guest_descriptor[2]^=1;
        reject("invalid_indexed_literal_sampler",execute);
        ps.bindings[2].guest_descriptor[2]^=1;
        ps.bindings[1].image_samplers[1]|=1;
        reject("invalid_indexed_literal_sampler",execute);
        ps.bindings[1].image_samplers[1]^=1;
        ps.indexed_sampler_sites->at(0)=1;
        reject("invalid_indexed_binding_state",execute);
        ps.indexed_sampler_sites.reset();
        reject("invalid_indexed_sample",execute);
    }
    item.fragment = [library newFunctionWithName:@"ps_bgra"];
    ps[@"entry_point"]=@"ps_bgra";
    ps[@"buffer_size_table_index"]=@25;
    ps[@"resources"]=resources(@2,@0,@0);
    for (bool srgb : {false,true}) {
        Fixture ordinary;
        ordinary.bgra(srgb);
        const auto pixels = replay_bound_indexed_batch(queue,target,initial,item,vs,
            indexed_binding_inputs(ordinary,ordinary.draw));
        ordinary.indirect_uv(srgb);
        const auto extended = replay_bound_indexed_batch(queue,target,initial,item,vs,
            indexed_binding_inputs(ordinary,ordinary.draw,IndexedBindingScope::independent));
        if (pixels!=extended) throw std::runtime_error("extended indexed BGRA mismatch");
        // Green averages black and white in linear space. Only blue changes between views.
        if (pixels.size()!=initial.size()) throw std::runtime_error("short BGRA output");
        for (size_t i=0;i<pixels.size();i+=4)
            if (std::abs(int(pixels[i])-(srgb ? 55 : 128))>1 || (pixels[i+1]!=127 && pixels[i+1]!=128) ||
                pixels[i+2]!=255 || pixels[i+3]!=64)
                throw std::runtime_error("wrong indexed BGRA sample or buffer order");
    }
}
}
int main(int argc, char** argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--resources") {
        check_resources();
        return 0;
    }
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
