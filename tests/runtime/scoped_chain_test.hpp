#pragma once

#include "scoped_chain_sync.hpp"
#include "scoped_chain_draw.hpp"
#include "scoped_queue.hpp"

namespace {
void test_chain_geometry(auto dispatch) {
    using W = uint32_t;
    const auto surface = gpu::rgba_tiles(0x800000,16,16);
    std::map<W,W> cx{initial_scissors.begin(),initial_scissors.end()};
    cx[0xc]=0;
    cx[0xd]=0x100010;
    cx[0x90]=0x80050001;
    cx[0x94]=0x80000006;
    cx[0x95]=0x000e000f;
    cx[0x292]=2;
    cx[0x1e0]=0x20010001;
    cx[0x1b6]=2;
    cx[0x191]=0;
    cx[0x192]=0x403;
    const std::array viewport{4.f,8.f,-4.f,8.f,1.f,0.f};
    for (W i=0;i<6;++i) cx[0x10f+i]=std::bit_cast<W>(viewport[i]);
    constexpr uint64_t buffer=base+0x3000;
    std::map<W,W> sh{{0x8b,0x30004},{0x8c,W(buffer>>4)},{0x8d,W(buffer>>36)|(7<<12)},
                     {0xb,4},{0xc,0x76540000},{0xd,0}};
    auto resolve=[&](W first,W count) {
        return resolve_chain_draw([&](W r){return cx.at(r);},[&](W r){return sh.at(r);},
            4,first,count,16,16,[](bool ok){if (!ok) throw std::runtime_error("bad_state");});
    };
    auto reject=[](auto run) {
        try { run(); }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("invalid_chain_geometry_accepted");
    };
    // Invalid argument addresses, missing fields and unsupported register
    // writes must fail before attempting to read any guest bytes.
    std::array<W,5> packet{0xc0032400,4,0x280,0x280,2};
    unsigned reads=0;
    auto indirect=[&](uint64_t base,size_t length=5) {
        chain_indirect_range(std::span(packet).first(length),base,
            [&](uint64_t,size_t){++reads; return std::array<uint8_t,16>{};},
            [](bool ok){if (!ok) throw std::runtime_error("invalid_arguments");});
    };
    reject([&]{indirect(0);});
    reject([&]{indirect(buffer,4);});
    reject([&]{indirect((1ull<<48)-16);});
    packet[1]=2;
    reject([&]{indirect(buffer);});
    packet[1]=4;
    packet[2]=0x8e;
    reject([&]{indirect(buffer);});
    check(!reads);
    check(chain_argument_base(std::array<W,4>{0xc0021100,1,0x1004,0},
        [](bool ok){check(ok);})==0x1004);
    reject([&]{resolve(0,4);});
    reject([&]{resolve(UINT32_MAX-2,3);});
    cx[0x95]=0x40004;
    reject([&]{resolve(0,3);});
    cx[0x95]=0xe000f;
    auto draw=resolve(1,6);
    check(draw.pixel[0]==0x76540000 && draw.scissor==std::array<W,4>{6,5,15,14});
    // Load by absolute vertex ID, export PARAM3 and select it through
    // ATTR1. The leading record must be skipped. Two complementary faces
    // use different provoking colors, exposing repeated local IDs.
    std::array<W,26> vs{
        0xbefc03ff,0x1003,0xbf900009,0xbefe0381,0xbeff0380,0xf8000941,0,0xbefe0387,
        0x8f808408,0x8701ff01,65535,0x8801ff01,65536,0xbe8203ff,112,0xbe8303ff,0x30005004,
        0xd569000a,(261u<<9)|144u,0xe0381000,0x80000c0a,0xf80008cf,0x0f0e0d0c,
        0xf800023f,0x0f0e0d0c,0xbf810000};
    std::array<W,10> ps{0xbefc0302,0xc8120702,0xc8160602,0xc81a0502,0xc81e0402,
                              0x5e100b04,0x5e120f06,0xf8001c0f,0x0908,0xbf810000};
    const std::array<std::array<float,4>,7> values{{
        {0,0,0,0},{-1,1,0,1},{1,1,0,1},{-1,-1,0,1},
        {1,-1,1,1},{-1,-1,1,1},{1,1,1,1}}};
    auto bytes=[](const auto& v) {
        return std::span(reinterpret_cast<const uint8_t*>(v.data()),sizeof(v));
    };
    auto read=[&](uint64_t at,size_t n) {
        check(at==buffer && n==sizeof(values));
        return bytes(values);
    };
    std::vector<uint8_t> original(surface.size,0xa5);
    ScopedChainState::Image image{surface,{},original};
    auto execute=[&] {
        stage_chain_triangles(draw,bytes(vs),bytes(ps),read,[&](auto triangle){image.triangle(triangle);});
    };
    execute();
    auto expected=original;
    for (W y=5;y<12;++y) for (W x=6;x<12;++x) {
        const W color=x+y+1<16 ? 0x00ff00ff : 0xff00ffff;
        std::memcpy(expected.data()+gpu::guest_surface_offset(surface,x,y),&color,4);
    }
    check(image.pixels==expected);
    // Select the same buffer through s[10:11]. The unused leading
    // pair is null and must never trigger a speculative guest read.
    sh[0x8b]=0x30008;
    sh[0x8e]=sh[0x8c];
    sh[0x8f]=sh[0x8d];
    sh[0x8c]=sh[0x8d]=0;
    vs[8]=0x8f80840a;
    draw=resolve(1,6);
    image.pixels=original;
    execute();
    check(image.pixels==expected);
    dispatch(cx,sh,bytes(vs),bytes(ps),bytes(values),surface,original,expected);
    draw.pixel_count=0;
    ps[0]=0xbefc0300; // primitive mask immediately follows the empty PS bank
    image.pixels=original;
    execute();
    check(image.pixels==expected);
    ps[0]=0xbefc0302;
    reject(execute); // s2 is now undefined
    draw=resolve(1,6);
    draw.vertex[3]-=1u<<12; // shader descriptor exceeds the bound view
    reject(execute);
    draw=resolve(1,6);
    draw.vertex_count=3; // s11 unavailable
    reject(execute);
    check(image.pixels==expected);
    sh[0x8b]=0x30004;
    sh[0x8c]=sh[0x8e];
    sh[0x8d]=sh[0x8f];
    vs[8]=0x8f808408;
    // Turn the two faces into one indexed list. Reverse winding without
    // changing the provoking vertices. The selected interval starts one
    // element into the buffer. The disabled SGPR ignores vertexOffset.
    auto valid=[](bool ok){if (!ok) throw std::runtime_error("invalid_arguments");};
    const std::array<W,5> indexed{0xc0032500,4,0x280,0x280,0};
    std::array<W,5> args{6,1,1,UINT32_MAX,0};
    gpu::DrawState index{.base=0x20000,.capacity=7,.type=0x400};
    auto indexed_read=[&](uint64_t at,size_t n) {
        std::vector<uint8_t> data(n);
        if (at==buffer+4) {
            check(n==sizeof(args));
            std::memcpy(data.data(),args.data(),n);
        } else {
            const auto width=std::array{2u,4u,1u}.at(index.type-0x400);
            check(at==index.base+width && n==width*6);
            const std::array<W,6> elements{1,3,2,4,6,5};
            for (unsigned i=0;i<6;++i)
                std::memcpy(data.data()+i*width,&elements[i],width);
        }
        return data;
    };
    auto select=[&]{return chain_indirect_range(indexed,buffer,indexed_read,valid,index);};
    for (unsigned type:{0x400u,0x401u,0x402u}) {
        index.type=type;
        const auto range=select();
        check(range.indexed && range.ids==std::vector<W>{1,3,2,4,6,5});
        draw=resolve(range.first,range.count);
        draw.ids=range.ids;
        image.pixels=original;
        execute();
        check(image.pixels==expected);
    }
    index.type=0x440;
    reject(select);
    index.type=0x400;
    index.capacity=6;
    reject(select);
    index.capacity=7;
    args[3]=uint32_t(-3);
    args[4]=1;
    check(select().ids==std::vector<W>{1,3,2,4,6,5});
    ScopedChainState restart;
    restart.uc[0x242]=4;
    restart.uc[0x24b]=1;
    restart.indices=index;
    restart.argument_base=buffer;
    ScopedQueueRegisters registers;
    ChainDrawPackets restart_packets{indexed};
    reject([&]{reduce_chain_draw(restart,registers,restart_packets,indexed_read,valid);});
    args[1]=0;
    check(!select().count);
    args[1]=1;
    args[0]=0;
    check(!select().count);

    // DRAW_INDEX_2 supplies its own window without rebinding INDEX_BASE
    // or INDEX_BUFFER_SIZE. Only the six selected elements may be read.
    std::array<W,6> direct{0xc0042700,9,lo(buffer),hi(buffer),6,0};
    std::array<W,6> elements{0,2,1,3,5,4};
    index.capacity=2;
    ScopedChainState state;
    state.uc[0x242]=4;
    state.instances=1;
    reads=0;
    auto select_direct=[&](size_t length=6) {
        ChainDrawPackets packets{std::span(direct).first(length),0,index,1};
        return reduce_chain_draw(state,registers,packets,[&](uint64_t at,size_t n) {
            ++reads;
            const auto width=std::array{2u,4u,1u}.at(index.type-0x400);
            check(at==buffer && n==width*elements.size());
            std::vector<uint8_t> data(n);
            for (size_t i=0;i<elements.size();++i)
                std::memcpy(data.data()+i*width,&elements[i],width);
            return data;
        },valid);
    };
    for (W type:{0x400u,0x401u,0x402u}) {
        index.type=type;
        const auto range=select_direct();
        check(range.indexed && range.count==6 && range.ids==std::vector<W>{1,3,2,4,6,5});
        check(state.indices.base==index.base && state.indices.capacity==2 && state.indices.type==type);
    }
    state.indices.type=state.uc[0x243]=index.type=0;
    reject(select_direct);
    index.type=0x440;
    reject(select_direct);
    index.type=0x401;
    reject([&]{select_direct(5);});
    for (auto [field,value]:std::array<std::array<W,2>,5>{{
            {0,0xc0042701},{1,5},{2,lo(buffer)+2},{3,0x10000},{5,0x20}}}) {
        const auto saved=direct[field];
        direct[field]=value;
        reject(select_direct);
        direct[field]=saved;
    }
    state.instances=2;
    reject(select_direct);
    state.instances=1;
    state.uc[0x24b]=1;
    reject(select_direct);
    state.uc[0x24b]=0;
    state.uc[0x242]=2;
    reject(select_direct);
    state.uc[0x242]=4;
    check(reads==3);
    index.type=0x400;
    elements.back()=0x1234;
    check(select_direct().ids.back()==0x1235);
    index.type=0x401;
    elements.back()=UINT32_MAX;
    reject(select_direct);
    check(reads==5);

    // Disabled draw-ID and SGPR destinations permit ordered concatenation
    // of complete triples even when the argument stride includes padding.
    std::array<W,16> multi{0xc0017904,0x342,0xc6000008,
        0xc0082c00,0,0x280,0x280,0x280,2,0,0,20,2,0xc0017904,0x342,0xc6000000};
    const std::array<W,9> records{3,1,4,0,0xdeadbeef,3,1,1,0};
    auto automatic=[&] {
        return chain_indirect_range(multi,buffer,[&](uint64_t at,size_t n){
            check(at==buffer && n==sizeof(records));
            return bytes(records);
        },valid,{},7);
    };
    // Even with different recorded startVertex values, both primitives
    // begin at GE_INDX_OFFSET when their SGPR destinations are disabled.
    const auto repeated=automatic();
    check(!repeated.indexed && repeated.ids==std::vector<W>{7,8,9,7,8,9});
    multi[5]=multi[6]=multi[7]=0;
    check(automatic().ids==std::vector<W>{7,8,9,7,8,9});
    multi[9]=4; // no count-address flag
    reject(automatic);
    multi[9]=0;
    multi[11]=12;
    reject(automatic);
    multi[11]=20;
    multi[15]^=1;
    reject(automatic);
    multi[15]^=1;
    multi[7]|=1u<<31;
    reject(automatic);

    draw=resolve(5,3);
    reject(execute); // last vertex beyond the bound view
    draw=resolve(1,3);
    draw.interpolants[1]=0x402;
    reject(execute);
    check(image.pixels==expected);

    // Replace one interpolation with V_MOV_B32 v4,s0. Only the PS
    // binding contributes red. The vertex descriptor remains unchanged.
    draw=resolve(1,3);
    draw.pixel[0]=std::bit_cast<W>(.5f);
    ps[1]=0x7e080200;
    execute();
    check(image.pixels[gpu::guest_surface_offset(surface,6,5)]==128);

    cx[0x204]=0x80000;
    cx[0x205]=0x1000248;
    using namespace scoped_detail;
    std::array<ScopedEffectVertex,3> corners{};
    corners[0].position={.5f,-.5f,0,1};
    corners[1].position={-.5f,.5f,0,1};
    corners[2].position={.5f,.5f,0,1};
    for (auto& v:corners) v.color={0,1,0,1};
    auto pixels=original;
    auto rectangle=[&] {
        raster_chain_effect_to(corners,EffectPixel{},cx,read,surface,
            [&](bool clear){check(!clear);return std::span(pixels);},nullptr,draw.scissor,{0,0,16,16});
    };
    rectangle();
    expected=original;
    for (W y=5;y<12;++y) for (W x=6;x<12;++x) {
        constexpr W green=0xff00ff00;
        std::memcpy(expected.data()+gpu::guest_surface_offset(surface,x,y),&green,4);
    }
    check(pixels==expected);
    check(chain_filled(0,false) && chain_filled(0x248,false) && !chain_filled(1,false));
    check(!chain_filled(0x8,false) && !chain_filled(1<<19,false));
    cx[0x205]=3; // implicit fill, rectangle culling disabled by topology
    cx[0x1e0]=0;
    pixels=original;
    rectangle();
    check(pixels==expected);
    cx[0x205]=0x1000248;
    cx[0x1e0]=0x20010001;
    corners[2].position[0]=0;
    reject(rectangle);

    // Compare the identity optimization with the general rasterizer on
    // the same textured draw by reordering the three supplied corners.
    const auto wide=gpu::rgba_tiles(0x800000,129,3);
    EffectPixel pixel;
    pixel.textured=true;
    pixel.image={0x9000,0x03800000,32|(2<<14),0x91b00fac,0,0x700000,0,0};
    std::vector<uint8_t> texture(wide.size);
    for (size_t i=0;i<texture.size();++i) texture[i]=uint8_t(i*17);
    for (unsigned i=0;i<3;++i) {
        const float u=i==2, v=i!=0;
        corners[i]={{2*u-1,1-2*v,0,1},{1,1,1,1},{u,v}};
    }
    auto render=[&] {
        std::vector<uint8_t> out(wide.size,0x56);
        raster_chain_effect_to(corners,pixel,cx,[&](uint64_t at,size_t n){
            check(at==0x900000 && n==wide.size);
            return std::span<const uint8_t>(texture);
        },wide,[&](bool){return std::span(out);},nullptr,{0,0,129,3},{0,0,129,3});
        return out;
    };
    for (W blend:{0x20010001u,0x65010501u}) {
        cx[0x1e0]=blend;
        auto fast=render();
        std::swap(corners[0],corners[2]);
        check(render()==fast);
        std::swap(corners[0],corners[2]);
    }
}

// Two overlapping rectangles use distinct absolute IDs. The draw's one
// image must survive all vertex loads from the same scratch provider.
void test_chain_rectangles() {
    using W=uint32_t;
    const std::array<W,20> vs{
        0xbefc03ff,0x1003,0xbf900009,0xbefe0481,0xf8000941,0,0xbefe0487,
        0xe00c2000,0x80020105,0xe00c2000,0x80030805,0x7e0c0280,0x7e0e0280,
        0xf80008cf,0x04030201,0xf800020f,0x0b0a0908,0xf8000213,0x00000706,
        0xbf810000};
    const std::array<W,35> ps{
        0xbefc0302,0xf40c0000,0xfa000000,0xbf8cc07f,
        0xbe8a04ff,0x0af00000,0xb0080400,0x92098c8c,0xbeea047e,0xbefe0a7e,
        0xc8180400,0xc81c0500,0xc8190401,0xc81d0501,
        0xf0800f09,0x00400806,0xbefe046a,0xbf8c3f70,
        0xc8080000,0xc80c0100,0xc8100200,0xc8140300,
        0xc8090001,0xc80d0101,0xc8110201,0xc8150301,
        0x10040508,0x10060709,0x1008090a,0x100a0b0b,
        0x5e000702,0x5e020b04,0xf8001c0f,0x100,0xbf810000};
    auto surface=gpu::rgba_tiles(0x800000,8,4);
    std::array<W,8> descriptor{0x9000,0x03800000,32|(2<<14),0x91b00fac,0,0x700000,0,0};
    const auto image=gpu::tiled_image_geometry(descriptor);
    std::map<W,W> cx{{0x1b3,2},{0x1b4,2},{0x1c2,1},{0x204,0x80000},
                     {0x205,0x1000248},{0x1e0,0x20010001}};
    ChainDraw draw{};
    draw.rectangle=true;
    draw.raster={0,0,8,4,0,0,8,4,gpu::BlendMode::disabled,6,1};
    draw.scissor={0,0,8,4};
    draw.vertex_count=8;
    draw.vertex={0x10000,16<<16,7,0x4dfac,0x20000,16<<16,7,0x4dfac};
    draw.pixel_count=draw.input_count=2;
    draw.pixel[0]=0x30000;
    draw.interpolants[1]=1;
    using Vec=std::array<float,4>;
    const std::array<Vec,7> positions{{{}, {-1,1,0,1},{-1,-1,0,1},{.5f,-1,0,1},
                                          {0,1,0,1},{0,-1,0,1},{1,-1,0,1}}};
    std::vector<uint8_t> scratch,pixels(surface.size,0xa5);
    unsigned samples=0,writes=0;
    auto input=[&](uint64_t at,size_t n) -> std::span<const uint8_t> {
        scratch.assign(n,255);
        if (at>=0x800000) {
            ++samples;
            check(at==image.address && n==image.size);
        } else if (at==0x30000) {
            check(n==sizeof(descriptor));
            std::memcpy(scratch.data(),descriptor.data(),n);
        } else {
            const auto id=(at&0xffff)/16;
            check(n==16 && id>=1 && id<=6 && (at==0x10000+16*id || at==0x20000+16*id));
            const Vec color=id<4 ? Vec{1,0,0,1} : Vec{0,1,0,1};
            std::memcpy(scratch.data(),(at<0x20000 ? positions[id] : color).data(),n);
        }
        return scratch;
    };
    ScopedChainState sources;
    auto execute=[&] {
        stage_chain_effect(cx,draw,std::bit_cast<std::array<uint8_t,sizeof(vs)>>(vs),
            std::bit_cast<std::array<uint8_t,sizeof(ps)>>(ps),input,surface,
            [&](bool){++writes;return std::span(pixels);},nullptr,sources);
    };
    draw.vertex[2]=6;
    try { execute(); throw std::logic_error("short_vertex_buffer_accepted"); }
    catch (const std::runtime_error& e) {
        check(e.what()==std::string_view("unsupported_scoped_effect_vertex") && !writes && !samples);
    }
    draw.vertex[2]=7;
    execute();
    std::vector<uint8_t> expected(surface.size,0xa5);
    for (W y=0;y<4;++y) for (W x=0;x<8;++x) {
        const W color=x<4 ? 0xff0000ff : 0xff00ff00;
        std::memcpy(expected.data()+gpu::guest_surface_offset(surface,x,y),&color,4);
    }
    check(samples==1 && writes==2 && pixels==expected);
    cx[0x1b3]=cx[0x1b4]=0x20;
    std::ranges::fill(pixels,0xa5);
    execute();
    check(samples==2 && writes==4 && pixels==expected);
    cx[0x1b4]=2;
    try { execute(); throw std::logic_error("mismatched_pixel_inputs_accepted"); }
    catch (const std::runtime_error& e) {
        check(e.what()==std::string_view("unsupported_scoped_chain_effect") && writes==4 && samples==2);
    }

    // A DCC descriptor can only borrow the matching expanded attachment.
    cx[0x1b3]=2;
    samples=writes=0;
    constexpr uint64_t keys=0xa03000;
    descriptor[6]=0x6b0000 | (W(keys>>8)<<24);
    descriptor[7]=W(keys>>16);
    try { gpu::tiled_image_geometry(descriptor); throw std::logic_error("accepted_standalone_dcc"); }
    catch (const gpu::Error& e) { check(std::string_view(e.reason)=="unsupported_tiled_image"); }
    auto reject=[&] {
        try { execute(); throw std::logic_error("accepted_invalid_chain_texture"); }
        catch (const gpu::Error&) {}
        catch (const std::runtime_error&) {}
        check(!samples && !writes && pixels==expected);
    };
    reject(); // Missing producer.
    auto& prior=sources.images[image.address];
    prior.surface=image;
    prior.dcc_keys=keys;
    prior.pixels.resize(image.size-1);
    reject();
    prior.pixels.resize(image.size);
    prior.dcc_keys=0;
    reject(); // An uncompressed attachment is not a DCC producer.
    prior.dcc_keys=keys;
    for (auto [word,bit] : std::array<std::pair<W,W>,4>{{
            {0,0x200}, {6,0x10000000}, {6,0x10000}, {2,1}}}) {
        // Wrong color, wrong metadata, bad DCC flags, different width with identical padding.
        descriptor[word]^=bit;
        reject();
        descriptor[word]^=bit;
    }
    const auto target=surface.address;
    surface.address=image.address;
    reject();
    surface.address=keys & ~uint64_t{65535};
    reject(); // Feedback through the metadata plane.
    surface.address=target;
    try { sources.read(target,image.address,image.size,input); throw std::logic_error("accepted_raw_dcc"); }
    catch (const std::runtime_error& e) { check(std::string_view(e.what())=="scoped_chain_input_alias"); }

    // UV zero wraps to four corners, including the second 128-pixel tile.
    const std::array<uint8_t,4> texel{64,128,192,255};
    for (W y : {0u,image.height-1}) for (W x : {0u,image.width-1})
        std::ranges::copy(texel,prior.pixels.begin()+gpu::guest_surface_offset(image,x,y));
    std::ranges::fill(pixels,0xa5);
    execute();
    for (W y=0;y<4;++y) for (W x=0;x<8;++x) {
        const auto channel=x<4 ? 0 : 1;
        expected[gpu::guest_surface_offset(surface,x,y)+channel]=texel[channel];
    }
    check(!samples && writes==2 && pixels==expected);
}

void test_chain_forwarding() {
    test_chain_rectangles();
    constexpr uint64_t source=0x10000, destination=0x20000;
    ScopedChainState state;
    auto& pixels=state.images[source].pixels;
    pixels.resize(128);
    for (unsigned i=0;i<pixels.size();++i) pixels[i]=uint8_t(i);
    unsigned calls=0;
    auto guest=[&](uint64_t,size_t n) {
        ++calls;
        return std::vector<uint8_t>(n,0xee);
    };
    check(state.read(destination,source,128,guest)==pixels);
    check(state.read(destination,source+125,3,guest)==std::vector<uint8_t>{125,126,127});
    auto reject=[&](uint64_t target,uint64_t at,size_t n,std::string_view reason) {
        try { (void)state.read(target,at,n,guest); }
        catch (const std::runtime_error& error) {
            check(reason==error.what());
            return;
        }
        throw std::runtime_error("accepted_invalid_forwarding");
    };
    reject(source,source+4,8,"scoped_chain_input_alias");
    reject(destination,source-1,2,"scoped_chain_input_alias");
    reject(destination,source+127,2,"scoped_chain_input_alias");
    reject(destination,UINT64_MAX-2,4,"invalid_scoped_chain_input");
    check(!calls);
    for (auto at : {source-4,source+128})
        check(state.read(destination,at,4,guest)==std::vector<uint8_t>(4,0xee));
    check(calls==2);
}

void test_scoped_chain(cpu::Engine& engine, const services::ScopedMap& mappings,
                       auto store, auto snapshot, auto recapture) {
    constexpr auto child = descriptor + 80;
    constexpr auto jump = [](uint64_t target, uint32_t count) {
        return std::array<uint32_t,4>{0xc0023f00,lo(target),hi(target),0x2f300000 | count};
    };
    constexpr std::array<uint32_t,20> parent{
        0xc0004600,0x40f, 0xc0004600,0x410, 0xc0004600,0x407, 0xc0004200,0,
        0xc0065800,0,guest_page>>8,0,lo(base>>8),hi(base>>8),0x19,0x2d388,
        0xc0023f00,lo(child),hi(child),0x2f3000b8};
    auto submit = [&](auto words) {
        store(dcb,words);
        store(descriptor,std::array<uint64_t,2>{dcb,words.size()});
        return recapture();
    };
    auto resolve = [&](auto& capture) {
        return resolve_scoped_chain(engine,mappings,capture,descriptor);
    };
    auto reject = [&](auto words) {
        auto capture = submit(words);
        const auto before = capture;
        const auto memory = snapshot();
        try { resolve(capture); }
        catch (const std::runtime_error&) {
            check(before == capture && snapshot() == memory);
            return;
        }
        throw std::runtime_error("invalid_chain_accepted");
    };

    store(child,jump(dcb,4));
    reject(jump(child,4));
    reject(jump(dcb,4));
    reject(jump(child,0));
    reject(jump(child+1,4));
    reject(jump(descriptor,4));
    reject(jump(slot,4)); // GPU visible, outside the owner's mappings.
    reject(jump(base+guest_page-8,4));
    auto invalid = jump(child,4);
    invalid.back() ^= 1u<<20;
    reject(invalid);
    reject(std::array<uint32_t,5>{0xc0023f00,lo(child),hi(child),0x2f300004,0xffff1000});

    // An embedded header in a NOP payload must never be followed.
    auto embedded = submit(std::array<uint32_t,5>{0xc0031000,0xc0023f00,0,0,0x2f300004});
    const auto original = embedded;
    check(resolve(embedded).parents.empty() && embedded == original);

    // Verify both sides of the jump-depth limit on disjoint little buffers.
    for (unsigned i=0; i<16; ++i) store(child+i*16,jump(child+(i+1)*16,4));
    store(child+16*16,std::array<uint32_t,4>{0xc0021000});
    reject(jump(child,4));
    auto deep = submit(jump(child+16,4));
    check(resolve(deep).parents.size()==16 && deep.commands.address==child+16*16);

    engine.protect_gpu_readonly(base,guest_page);
    std::array<uint32_t,184> terminal{0xc0b61000};
    store(child,terminal);
    auto captured = submit(parent);
    const auto root = captured.commands;
    const auto chain = resolve(captured);
    check(chain.parents.size()==1 && chain.parents.front()==root && captured.commands.address==child &&
          std::ranges::equal(captured.commands.words,terminal));
    store(child,0u);
    check(captured.commands.words.front()==terminal[0]);
    engine.protect_data(base,guest_page,6);

    // Reuse the two-face oracle with a real root -> child submission.
    // The root supplies the vertex offset, the child loads both register
    // banks and the shader selects the second pair of vertex user words.
    test_chain_geometry([&](auto cx, auto sh, auto vs, auto ps, auto vertices,
                            auto surface, const auto& original, const auto& expected) {
        using W = uint32_t;
        auto maps = mappings;
        store(slot,surface.address);
        auto all = [](uint64_t,uint64_t) { return true; };
        check(!maps.map(engine,{.rdi=slot,.rsi=surface.size,.rdx=0x32,.rcx=0x10,.r8=guest_page},all,all));
        store(slot,base);
        engine.write(surface.address,original);
        engine.write(base+0x3000,vertices);
        auto owned = [&](uint64_t at,size_t n,bool) { return maps.owns_virtual(at,n); };
        services::ScopedShader shaders;
        auto program = [&](W type,W reg,uint64_t header,auto code) {
            std::array<W,28> meta{};
            meta[0]=0x34333231;
            meta[1]=0x18;
            meta[8]=64;
            meta[16]=sizeof(meta);
            meta[17]=code.size();
            meta[22]=type<<16;
            meta[23]=2;
            meta[24]=reg;
            meta[26]=reg+1;
            store(header,meta);
            const auto at=header+256;
            engine.write(at,code);
            check(!shaders.create(engine.memory(),slot+8,header,at,owned));
            sh[reg]=lo(at>>8);
            sh[reg+1]=hi(at>>8);
        };
        program(2,0xc8,base+0x1000,vs);
        program(1,8,base+0x1200,ps);
        cx.insert({{0x318,W(surface.address>>8)},{0x390,0},{0x3b0,(15<<14)|15},
                   {0x31c,0x8028},{0x31e,0x48},{0x3b8,0x4dc6c000},{0x8e,15},{0x8f,15},
                   {0x206,0x43f},{0x1c5,4},{0x203,0x10},{0x204,0x80000}});
        for (W key : {0x31b,0x31d,0x31f,0x321,0x398,0x3a0,0x323,0x324,0x325,0x3a8,0x200,0x205})
            cx[key]=0;
        constexpr auto context=base+0x2000, shader=base+0x2800;
        auto table=[&](uint64_t at,const auto& bank) {
            for (auto [reg,value] : bank) {
                store(at,std::array<W,2>{reg,value});
                at+=8;
            }
        };
        table(context,cx);
        const std::array<W,40> packets{
            0xc0064900,0x528,0x20010000,lo(labels),hi(labels),9,0,0,
            0xc0039f00,lo(context),hi(context),0x80000000,W(cx.size()),
            0xc0036300,lo(shader),hi(shader),0x80000000,W(sh.size()),
            0xc0017900,0x242,4,0xc0002f00,1,0xc0012d00,6,2,
            0xc004105c,5,1,1,0,0,
            0xc0064900,0x528,0x20010000,lo(labels+8),hi(labels+8),8,0,0};
        auto pixels=[&] {
            std::vector<uint8_t> data(surface.size);
            engine.read(surface.address,data);
            return data;
        };
        auto render=[&](const auto& stream) {
            store(child,stream);
            const auto target=jump(child,stream.size());
            table(shader,sh);
            auto capture=submit(std::array<W,7>{0xc0017900,0x24a,1,target[0],target[1],target[2],target[3]});
            check(scoped_queue_work(capture,false)==ScopedQueueWork::chain);
            auto parents=resolve_scoped_chain(engine,maps,capture,descriptor);
            ScopedQueueRegisters registers;
            ScopedChainState state;
            ScopedWriteSet journal(engine,maps,capture,descriptor);
            const auto before=snapshot();
            const auto flip=stage_scoped_chain(capture,parents,journal,[]{return tick;},
                [&](auto packets,auto& writes,W,W) {
                    stage_scoped_chain_draw(engine,maps,shaders,state,registers,packets,writes,owned);
                });
            state.stage(journal);
            check(flip.handle==5 && flip.index==1 && state.last_target==surface.address);
            check(before==snapshot() && pixels()==original);
            journal.commit();
        };
        store(labels,std::array<uint64_t,2>{});
        ++sh[8]; // unregistered pixel program after a staged release
        try { render(packets); throw std::logic_error("accepted_unregistered_chain_program"); }
        catch (const std::runtime_error& e) {
            check(e.what()==std::string_view("unverified_scoped_chain_shader"));
        }
        auto signals=[&] {
            std::array<uint8_t,16> data{};
            engine.read(labels,data);
            return std::bit_cast<std::array<uint64_t,2>>(data);
        };
        check(signals()==std::array<uint64_t,2>{} && pixels()==original);
        --sh[8];
        render(packets);
        check(signals()==std::array<uint64_t,2>{9,8} && pixels()==expected);

        // Replace DRAW_INDEX_AUTO with SET_UCONFIG_REG_INDEX and DRAW_INDEX_2.
        // The parent still contributes GE_INDX_OFFSET=1 to both faces.
        constexpr auto indices=base+guest_page-12;
        store(indices,std::array<uint16_t,6>{0,2,1,3,5,4});
        std::array<W,46> indexed{};
        auto next=std::copy_n(packets.begin(),23,indexed.begin());
        next=std::ranges::copy(std::array<W,9>{0xc0017a00,0x20000243,0x400,
            0xc0042700,9,lo(indices),hi(indices),6,0},next).out;
        std::copy(packets.begin()+26,packets.end(),next);
        engine.write(surface.address,original);
        store(labels,std::array<uint64_t,2>{});
        render(indexed);
        check(signals()==std::array<uint64_t,2>{9,8} && pixels()==expected);
        engine.write(surface.address,original);
        store(labels,std::array<uint64_t,2>{});
        auto reject_direct=[&](size_t field,W bad,std::string_view reason) {
            auto invalid=indexed;
            invalid[field]=bad;
            try { render(invalid); throw std::logic_error("accepted_invalid_draw_index_2"); }
            catch (const std::runtime_error& e) { if (e.what()!=reason) throw; }
            check(signals()==std::array<uint64_t,2>{} && pixels()==original);
        };
        reject_direct(26,0xc0032700,"invalid_scoped_chain");
        reject_direct(26,0xc0042701,"unsupported_scoped_submission");
        reject_direct(22,2,"unsupported_scoped_chain_draw"); // after a staged release
        reject_direct(28,lo(base+guest_page),"invalid_scoped_draw_input");

        // The same draw over a DCC clear must keep the packed alpha
        // outside the scissor and publish expanded metadata with color.
        const auto keys=surface.address+surface.size;
        store(slot,keys);
        check(!maps.map(engine,{.rdi=slot,.rsi=guest_page,.rdx=0x32,.rcx=0x10,.r8=guest_page+surface.size},all,all));
        store(slot,base);
        cx[0x31c]=0x10008028;
        cx[0x31e]=0x180028;
        cx[0x325]=W(keys>>8);
        table(context,cx);
        auto rerun=[&] {
            engine.write(surface.address,original);
            engine.write(keys,std::vector<uint8_t>(4096,0x40));
            store(labels,std::array<uint64_t,2>{});
            render(packets);
        };
        rerun();
        auto cleared=expected;
        for (size_t i=0;i<cleared.size();++i)
            if (cleared[i]==original[i]) cleared[i]=i%4==3 ? 0xff : 0;
        std::vector<uint8_t> metadata(4096);
        engine.read(keys,metadata);
        check(signals()==std::array<uint64_t,2>{9,8} && pixels()==cleared);
        check(std::ranges::all_of(metadata,[](auto v) { return v==0xff; }));
    });

    // Inherit SET_BASE and GE_INDX_OFFSET, then override both in the child.
    // With no SGPR destination, the argument startVertex is not a vertex ID.
    {
        using Record=std::array<uint32_t,4>;
        constexpr auto args=base+0x2000;
        constexpr auto second=args+32;
        const std::array<uint32_t,44> stream{
            0xc0064900,0x528,0x20010000,lo(labels),hi(labels),9,0,0,
            0xc0002f00,1,
            0xc0032400,4,0x280,0x280,2,
            0xc0017900,0x24a,9,0xc0012d00,3,2,
            0xc0021100,1,lo(second),hi(second),
            0xc0032400,0,0x280,0x280,2,
            0xc004105c,5,1,1,0,0,
            0xc0064900,0x528,0x20010000,lo(labels+8),hi(labels+8),8,0,0};
        auto run=[&](Record last, bool shortened, bool success) {
            store(args+4,Record{6,1,11,0});
            store(second,last);
            store(child,stream);
            const auto target=jump(child,stream.size());
            auto capture=submit(std::array<uint32_t,11>{
                0xc0017900,0x24a,7,0xc0021100,1,lo(args),hi(args),
                target[0],target[1],target[2],target[3]});
            const auto parents=resolve(capture);
            const auto before=snapshot();
            ScopedWriteSet writes(engine,mappings,capture,descriptor);
            ScopedChainState state;
            ScopedQueueRegisters regs;
            unsigned draws=0,reads=0;
            auto input=[&](uint64_t at,size_t n) {
                check(at==(reads++ ? second : args+4) && n==16);
                writes.protect_draw_input(at,n);
                std::vector<uint8_t> data(n-(shortened && at==second));
                engine.read(at,data);
                return data;
            };
            auto valid=[](bool ok){if (!ok) throw std::runtime_error("invalid_arguments");};
            try {
                stage_scoped_chain(capture,parents,writes,[]{return tick;},
                    [&](auto packets,auto&,auto,auto) {
                        const auto range=reduce_chain_draw(state,regs,packets,input,valid);
                        const std::array<uint32_t,3> first{7,9,9};
                        check(range.first==first.at(draws) && range.count==(draws ? 3 : 6));
                        ++draws;
                    });
                check(success && draws==3 && reads==2 && state.argument_base==second);
            } catch (const std::runtime_error& e) {
                check(!success && e.what()==std::string_view("invalid_arguments") &&
                      draws==2 && reads==2 && writes.size()==1);
            }
            check(state.uc.at(0x24a)==9 && state.instances==1 && snapshot()==before);
        };
        run({3,1,19,0},false,true);
        run({3,1,19,0},true,false);
        run({3,1,UINT32_MAX-1,123},false,true);
        run({3,2,19,0},false,false);
        run({4,1,19,0},false,false);
    }

    // Parent index setup and a memory-counted child draw. The second
    // record uses a different window. Never commit a release on rejection.
    {
        using W=uint32_t;
        constexpr auto args=base+0x2000, indices=args+128, count=args+256;
        const std::array<W,49> stream{
            0xc0064900,0x528,0x20010000,lo(labels),hi(labels),9,0,0,
            0xc0017900,0x242,4,0xc0002f00,1,0xc0017900,0x24a,11,
            0xc0017904,0x342,0xc6000005,
            0xc0083800,0,0x280,0x280,0x40000280,2,lo(count),hi(count),24,0,
            0xc0017904,0x342,0xc6000000,
            0xc0012d00,3,2,
            0xc004105c,5,1,1,0,0,
            0xc0064900,0x528,0x20010000,lo(labels+8),hi(labels+8),8,0,0};
        auto run=[&](W active,W last,uint64_t source,std::string_view error={}) {
            store(count,active);
            store(indices,std::array<uint16_t,6>{2,4,3,5,7,6});
            store(args,std::array<W,11>{3,1,0,UINT32_MAX,0,0,3,1,last,1,0});
            store(child,stream);
            auto target=jump(child,stream.size());
            auto capture=submit(std::array<W,16>{
                0xc0021100,1,lo(args),hi(args),0xc0012600,lo(source),hi(source),
                0xc0001300,6,0xc0017a00,0x20000243,0x400,
                target[0],target[1],target[2],target[3]});
            const auto parents=resolve(capture);
            const auto before=snapshot();
            ScopedWriteSet writes(engine,mappings,capture,descriptor);
            ScopedChainState state;
            ScopedQueueRegisters registers;
            unsigned draws=0,reads=0;
            auto input=[&](uint64_t at,size_t n) {
                ++reads;
                writes.protect_draw_input(at,n);
                std::vector<uint8_t> data(n);
                engine.read(at,data);
                return data;
            };
            auto valid=[](bool ok){if (!ok) throw std::runtime_error("invalid_arguments");};
            try {
                stage_scoped_chain(capture,parents,writes,[]{return tick;},
                    [&](auto packets,auto&,auto,auto) {
                        const auto range=reduce_chain_draw(state,registers,packets,input,valid);
                        if (!draws) {
                            std::vector<W> expected{2,4,3,5,7,6};
                            expected.resize(3*std::min(active,2u));
                            check(range.ids==expected && range.count==expected.size());
                        } else check(range.first==11 && range.count==3 && range.ids.empty());
                        ++draws;
                    });
                check(error.empty() && draws==2 && reads==(active ? 2+std::min(active,2u) : 1));
            } catch (const std::runtime_error& e) {
                check(!error.empty() && error==e.what() && !draws && writes.size()==1);
            }
            check(state.indices.base==source && state.indices.capacity==6 &&
                  state.uc.at(0x243)==0x400 && state.uc.at(0x24a)==11 &&
                  state.instances==1 && snapshot()==before);
        };
        run(2,3,indices);
        run(1,4,indices); // unused trailing record is out of range
        run(0,3,indices);
        run(3,3,indices); // count is capped by the packet maximum
        run(2,4,indices,"invalid_arguments");
        run(2,3,labels,"scoped_draw_read_after_write");
    }

    // Two release/wait pairs bracket a synthetic draw. The callback consumes
    // only register and draw packets, with the flip still pending.
    constexpr uint64_t tag=labels+24;
    std::vector<uint32_t> words;
    auto append=[&](std::initializer_list<uint32_t> block) {
        words.insert(words.end(),block);
    };
    auto signal=[&](uint32_t value) {
        append({0xc0064900,0x528,0x20010000,lo(tag),hi(tag),value,0,0,
                0xc0027904,0x342,0xc8010000|hi(tag),lo(tag),
                0xc0053c00,0x13,lo(tag),hi(tag),value,UINT32_MAX,0x19,
                0xc0017904,0x342,0xc8000000});
    };
    append({0xc0064900,0x06000528,0x20010000,lo(labels),hi(labels),0,0,0,
            0xc0064900,0x04000528,0x60010000,lo(labels+8),hi(labels+8),0,0,0,
            0xc0065800,0,0,0,0,0,0x19,0x2c380,
            0xc0064900,0x06000528,0x20010000,lo(labels+16),hi(labels+16),4,0,0});
    signal(1);
    const auto draw_at=words.size();
    for (unsigned i=0;i<17;++i) append({0xc0027600,i*2,0,0});
    append({0xc0002f00,1,0xc0017900,0x24a,0,0xc0012d00,3,2});
    const auto draw_end=words.size();
    append({0xc0004600,0x2e});
    signal(2);
    append({0xc0065800,0x80000000,guest_page>>8,0,lo(base>>8),hi(base>>8),0x19,0x9000,
            0xc004105c,5,1,1,lo(payload),hi(payload),
            0xc0064900,0x04000528,0x60010000,lo(labels+32),hi(labels+32),0,0,0,
            0xc0064900,0x0630e528,0x40010000,lo(labels+40),hi(labels+40),1,0,0});
    check(words.size()==terminal.size());
    std::ranges::copy(words,terminal.begin());
    // A failed parser must not sample a clock, invoke a draw or publish any
    // write. A draw rejection may follow staged releases, never a commit.
    auto check_failure=[&](const auto& capture, const auto& chain, bool fail_draw=false,
                           bool draw_seen=false) {
        auto original=capture;
        const auto before=snapshot();
        ScopedWriteSet journal(engine,mappings,capture,descriptor);
        unsigned draws=0, clocks=0;
        try {
            stage_scoped_chain(capture,chain,journal,[&] {return tick+clocks++;},
                [&](auto packets, auto& writes, uint32_t, uint32_t) {
                    ++draws;
                    check(writes.size()==4);
                    ScopedChainState state;
                    ScopedQueueRegisters pending_registers;
                    stage_scoped_chain_draw(engine,mappings,services::ScopedShader{},state,
                        pending_registers,packets,writes,[](auto...) {return false;});
                },nullptr,nullptr,nullptr,draw_seen);
        } catch (const std::runtime_error& e) {
            check(std::string_view(e.what())==(fail_draw ? "unsupported_scoped_chain_draw" :
                  "unsupported_scoped_submission"));
            check(snapshot()==before && original==capture && draws==unsigned(fail_draw) &&
                  clocks==unsigned(fail_draw) && journal.size()==(fail_draw ? 4 : 0));
            return;
        }
        throw std::runtime_error("missing_chain_failure");
    };
    // A graphics cache action can cover the final 256-byte block of the
    // address space without mapping it. Only the explicit draw runs.
    for (uint64_t at : {base+0x1000,base+0x1800}) {
        const uint32_t action=at==base+0x1000 ? 0x04000000u : 0x86000000u;
        const std::array<uint32_t,17> packets{
            0xc0065800,action,1,0,UINT32_MAX,0xff,0xffff,0x200,
            0xc0012d00,3,2,0xc0005900,0,0xc0023f00,0,0,0x2f300000};
        auto root=jump(at,packets.size());
        store(at,packets);
        auto capture=submit(root);
        const auto linked=resolve(capture);
        const auto before=snapshot();
        ScopedWriteSet writes(engine,mappings,capture,descriptor);
        unsigned draws=0;
        auto result=stage_scoped_chain(capture,linked,writes,
            []() -> uint64_t { throw std::logic_error("unexpected_acquire_clock"); },
            [&](auto draw,auto&,uint32_t,uint32_t) {
                check(draw.words.size()==3 && draw.words.front()==0xc0012d00);
                ++draws;
            });
        check(linked.rewind==at+11*4 && draws==1 && result.sync.acquires==1 &&
              !result.handle && !result.sync.interrupt && !result.sync.releases &&
              !result.sync.waits && !result.sync.dma && !writes.size());
        writes.commit();
        check(snapshot()==before);

        capture.queue_id=2;
        check_failure(capture,linked);
        auto invalid_acquire=[&](size_t word,uint32_t value) {
            auto bad=packets;
            bad[word]=value;
            store(at,bad);
            auto input=submit(root);
            const auto chain=resolve(input);
            check_failure(input,chain);
        };
        invalid_acquire(0,0xc0065802); // header flags
        invalid_acquire(1,0x0c000000); // reserved action
        invalid_acquire(1,0x04004000); // outside the chain executor's subset
        invalid_acquire(2,2); // wraps the 48-bit range
        invalid_acquire(3,0x100);
        invalid_acquire(5,0x100);
        invalid_acquire(6,0x10000);
        invalid_acquire(7,0x2000); // cache discard
        invalid_acquire(7,0x40000);
    }
    {
        store(child,terminal);
        auto invalid_parent=parent;
        invalid_parent[7]=1; // invalid payload for PFP_SYNC_ME at word 6
        auto capture=submit(invalid_parent);
        capture.sequence=41;
        auto parents=resolve(capture);
        check_failure(capture,parents);

        auto malformed=terminal;
        malformed[draw_at]=0xc002fe00; // unknown packet, redact payload
        malformed[draw_at+1]=0xdeadbeef;
        store(child,malformed);
        capture=submit(parent);
        capture.sequence=42;
        parents=resolve(capture);
        check_failure(capture,parents);

        malformed=terminal;
        malformed[draw_at+1]=0x8c; // valid first SET_SH_REG, invalid second register slot
        store(child,malformed);
        capture=submit(parent);
        capture.sequence=43;
        parents=resolve(capture);
        check_failure(capture,parents,true);
    }
    auto stage=[&](const auto& packets, bool stale=false) {
        store(child,packets);
        auto capture=submit(parent);
        auto parents=resolve(capture);
        ScopedWriteSet journal(engine,mappings,capture,descriptor);
        const auto before=snapshot();
        unsigned clocks=0, draws=0;
        auto result=stage_scoped_chain(capture,parents,journal,[&] {return tick+clocks++;},
            [&](auto span, auto& writes, uint32_t handle, uint32_t index) {
                check(std::ranges::equal(span,std::span(words).subspan(draw_at,draw_end-draw_at)));
                check(handle==5 && index==1 && writes.size()==4);
                ++draws;
            });
        check(before==snapshot() && result.handle==5 && result.index==1 && result.argument==payload &&
              draws==1 && clocks==2 && result.sync.acquires==3 && result.sync.waits==2 &&
              result.sync.releases==7);
        if (stale) store(dcb,0u);
        journal.commit();
    };
    auto rejected=[&](auto packets, std::string_view reason, bool stale=false) {
        const auto before=snapshot();
        try { stage(packets,stale); }
        catch (const std::runtime_error& error) {
            const auto after=snapshot();
            check(reason==error.what() &&
                  std::ranges::equal(std::span(before).last(guest_page-(labels-base)),
                                     std::span(after).last(guest_page-(labels-base))));
            return;
        }
        throw std::runtime_error("invalid_chain_stage_accepted");
    };
    store(labels,std::array<uint64_t,6>{UINT64_MAX,0,UINT64_MAX,UINT64_MAX,0,0});
    auto bad=terminal;
    bad[148]=1;
    rejected(bad,"unsatisfied_scoped_wait");
    bad=terminal;
    bad[183]=1;
    rejected(bad,"unsupported_scoped_submission");
    bad=terminal;
    bad[179]=lo(dcb);
    rejected(bad,"scoped_write_input_alias");
    rejected(terminal,"stale_scoped_commands",true);
    stage(terminal);
    std::array<uint8_t,48> bytes{};
    engine.read(labels,bytes);
    check(std::bit_cast<std::array<uint64_t,6>>(bytes)==std::array<uint64_t,6>{
        0xffffffff00000000,tick,0xffffffff00000004,0xffffffff00000002,tick+1,1});

    // A render wait selects a reusable display slot before any draw.
    // Unlike a label wait, this requires validation against video state.
    auto render=[&](const auto& packets,auto wait,std::string_view error={}) {
        auto head=parent;
        head.back()=0x2f300000|uint32_t(packets.size());
        engine.write(child,{reinterpret_cast<const uint8_t*>(packets.data()),packets.size()*4});
        auto capture=submit(head);
        auto parents=resolve(capture);
        ScopedWriteSet writes(engine,mappings,capture,descriptor);
        const auto before=snapshot();
        unsigned draws=0;
        try {
            auto result=stage_scoped_chain(capture,parents,writes,[] {return tick;},
                [&](auto,auto&,uint32_t,uint32_t) {++draws;},wait);
            check(error.empty() && draws==1 && result.sync.waits==3 && result.handle==5 &&
                  result.index==1 && snapshot()==before);
        } catch (const std::runtime_error& e) {
            check(!error.empty() && error==e.what() && !draws && !writes.size() && snapshot()==before);
        }
    };
    unsigned waits=0;
    auto validate=[&](uint32_t handle,uint32_t index) {
        check(handle==5 && index==1);
        ++waits;
    };
    auto waiting=words;
    waiting.insert(waiting.begin()+32,{0xc0021018,5,1,0});
    render(waiting,validate);
    check(waits==1);
    constexpr auto unsupported="unsupported_scoped_submission";
    render(waiting,nullptr,unsupported);
    render(waiting,[](uint32_t,uint32_t) {throw std::runtime_error("scoped_render_would_block");},
           "scoped_render_would_block");
    waiting[33]=0;
    render(waiting,validate,unsupported);
    waiting[33]=5;
    waiting[35]=1;
    render(waiting,validate,unsupported);
    check(waits==1);
    waiting[35]=0;
    waiting.insert(waiting.begin()+36,{0xc0021018,5,1,0});
    render(waiting,validate,unsupported);
    auto late=words;
    late.insert(late.begin()+draw_end,{0xc0021018,5,1,0});
    render(late,validate,unsupported);

    // A later submission issues two draws before the guest has published
    // its continuation. It has a new serial, but no display flip.
    words.resize(162);
    words[133]=0x52b;
    words[155]=0x82000000;
    append({0xc0027600,0x8c,5,6,0xc0012d00,3,2});
    // Only plain padding may separate the final draw from the patchable tail.
    auto padded=[&](std::initializer_list<uint32_t> padding, std::string_view error={}, uint32_t flags=0) {
        auto packets=words;
        packets.insert(packets.end(),padding);
        packets.insert(packets.end(),{0xc0005900,flags,0xc0023f00,0,0,0x2f300000});
        auto head=parent;
        head.back()=0x2f300000|uint32_t(packets.size());
        engine.write(child,{reinterpret_cast<const uint8_t*>(packets.data()),packets.size()*4});
        if (error=="invalid_scoped_chain") return reject(head);
        auto capture=submit(head);
        const auto linked=resolve(capture);
        check(linked.rewind==child+4*(words.size()+padding.size()) &&
              !scoped_rewind_ready(engine,mappings,linked,capture));
        if (error==unsupported) return check_failure(capture,linked);
        store(labels+8,uint64_t{});
        ScopedWriteSet writes(engine,mappings,capture,descriptor);
        auto before=snapshot();
        unsigned draws=0;
        const auto frame=stage_scoped_chain(capture,linked,writes,[]{return tick+2;},
            [&](auto,auto&,uint32_t,uint32_t) { ++draws; });
        check(draws==2 && !frame.handle && frame.sync.releases==5 && snapshot()==before);
        if (!error.empty()) {
            store(linked.rewind-4,1u); // Padding is part of the command snapshot.
            before=snapshot();
            try { writes.commit(); throw std::logic_error("accepted_stale_padding"); }
            catch (const std::runtime_error& e) { check(error==e.what() && snapshot()==before); }
            return;
        }
        writes.commit();
        engine.read(labels,bytes);
        check(std::bit_cast<std::array<uint64_t,6>>(bytes)[1]==tick+2);
    };
    padded({0xffff1000});
    padded({0xc0001000,0});
    padded({0xc0011000,0,0});
    padded({0xc0001000,0,0xc0021000,0,0,0});
    padded({0xc0021000,0,0,0},"stale_scoped_commands");
    padded({0xc0021000,0,0,1},unsupported);
    padded({0xc0021001,0,0,0},unsupported);
    padded({0xc0021024,0,0,0},unsupported);
    padded({0xc0021018,5,1,0},unsupported);
    padded({0xc0021000,0,0,0,0xc0012d00,3,2},unsupported);
    padded({0xc0031000,0,0,0},"invalid_scoped_chain"); // Length consumes REWIND.
    padded({0xc0021000,0,0,0},"invalid_scoped_chain",1);
    append({0xc0021000,0,0,0,0xc0005900,0,0xc0023f00,0,0,0x2f300000});
    auto next_parent=parent;
    next_parent.back()=0x2f300000|uint32_t(words.size());
    auto pending=submit(next_parent);
    pending.sequence=3;
    engine.write(child,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
    const auto paused=resolve(pending);
    const auto rewind=child+4*(words.size()-6);
    check(paused.rewind==rewind && pending.commands.words==words && pending.sequence==3);
    auto ready=[&] {return scoped_rewind_ready(engine,mappings,paused,pending);};
    check(!ready());
    const auto before=snapshot();
    ScopedWriteSet journal(engine,mappings,pending,descriptor);
    unsigned draws=0;
    auto result=stage_scoped_chain(pending,paused,journal,[] {return tick+2;},
        [&](auto span,auto& writes,uint32_t handle,uint32_t index) {
            const auto expected=draws ? std::span(words).subspan(162,7) :
                                        std::span(words).subspan(draw_at,draw_end-draw_at);
            check(!handle && !index && std::ranges::equal(span,expected) && writes.size()==4+draws);
            ++draws;
        });
    check(draws==2 && !result.handle && !result.sync.interrupt && result.sync.waits==2 &&
          result.sync.releases==5 && snapshot()==before && !ready());
    journal.commit();
    engine.read(labels,bytes);
    check(std::bit_cast<std::array<uint64_t,6>>(bytes)==std::array<uint64_t,6>{
        0xffffffff00000000,tick+2,0xffffffff00000004,0xffffffff00000002,tick+1,1});
    auto invalid_rewind=[&] {
        try { ready(); }
        catch (const std::runtime_error& error) {
            check(std::string_view(error.what())=="invalid_scoped_rewind");
            return;
        }
        throw std::runtime_error("invalid_rewind_accepted");
    };
    constexpr auto continuation=base+0x1000;
    const std::array<uint32_t,14> tail{
        0xc004105c,5,0,1,9,0,0xc0064900,0x528,0x40010000,lo(labels+40),hi(labels+40),2,0,0};
    store(continuation,tail);
    store(rewind+4,0x80000000u);
    invalid_rewind(); // valid bit without a target
    store(rewind+8,jump(slot,4));
    invalid_rewind(); // outside the submitting owner's mappings
    store(rewind+4,0u);
    store(rewind+8,jump(continuation,tail.size()));
    check(!ready()); // the guest may patch before publishing the valid bit
    auto reject_resume=[&](std::string_view reason) {
        auto copy=pending;
        try { resume_scoped_chain(engine,mappings,paused,copy,descriptor); }
        catch (const std::runtime_error& error) {
            check(reason==error.what() && copy==pending);
            return;
        }
        throw std::runtime_error("invalid_resume_accepted");
    };
    reject_resume("scoped_rewind_pending");
    store(rewind+4,0x80000001u);
    invalid_rewind();
    store(rewind+4,0x80000000u);
    store(child,0u);
    invalid_rewind();
    store(child,words[0]);
    store(rewind+8,jump(child,8));
    reject_resume("invalid_scoped_rewind"); // prefix already executed
    store(rewind+8,jump(dcb,2));
    reject_resume("invalid_scoped_rewind"); // original parent already executed
    store(rewind+8,jump(continuation,tail.size()));
    check(ready());
    // Re-read the published jump and execute just the continuation. Neither
    // the two completed draws nor the earlier labels may be replayed.
    auto invalid_tail=tail;
    invalid_tail.back()=1; // invalid RELEASE_MEM at word 6 after the flip
    store(continuation,invalid_tail);
    auto failed=pending;
    const auto continuation_chain=resume_scoped_chain(engine,mappings,paused,failed,descriptor);
    check_failure(failed,continuation_chain,false,draws!=0);
    store(continuation,tail);
    auto resume=pending;
    auto resumed=resume_scoped_chain(engine,mappings,paused,resume,descriptor);
    check(resumed.continuation && !resumed.rewind && resume.commands.address==continuation);
    ScopedWriteSet tail_writes(engine,mappings,resume,descriptor);
    const auto flip=stage_scoped_chain(resume,resumed,tail_writes,[] {return tick+3;},
                                       [&](auto,auto&,auto,auto) {++draws;},nullptr,nullptr,nullptr,draws!=0);
    check(draws==2 && flip.handle==5 && !flip.index && flip.argument==9 && tail_writes.size()==1);
    tail_writes.commit();
    engine.read(labels,bytes);
    check(std::bit_cast<std::array<uint64_t,6>>(bytes)==std::array<uint64_t,6>{
        0xffffffff00000000,tick+2,0xffffffff00000004,0xffffffff00000002,tick+1,2});

    // A first segment can publish synchronization before the first draw.
    // Relocate both linked buffers and leave the target unpublished.
    for (uint64_t prefix : {base+0x1600,base+0x2600,base+0x3200}) {
        const auto target=prefix+0x400, label=prefix+0x800;
        const std::array<uint32_t,30> sync{
            0xc0064900,0x528,0x60010000,lo(label),hi(label),0,0,0,
            0xc0065800,0,guest_page>>8,0,lo(base>>8),hi(base>>8),0x19,0x9000,
            0xc0064900,0x528,0x40010000,lo(label+8),hi(label+8),7,0,0,
            0xc0005900,0,0xc0023f00,0,0,0x2f300000};
        auto head=parent;
        std::ranges::copy(jump(prefix,sync.size()),head.end()-4);
        store(label,std::array<uint64_t,4>{});
        auto invalid_park=[&](auto root) {
            auto input=submit(root);
            const auto linked=resolve(input);
            check_failure(input,linked);
        };
        store(prefix,sync);
        invalid_park(jump(prefix+24*4,6)); // empty
        invalid_park(jump(continuation,tail.size())); // initial flip without a draw
        auto inherited=head;
        inherited[0]=0xc0001300;
        inherited[1]=4;
        invalid_park(inherited);
        auto bad_sync=sync;
        bad_sync[23]=1; // reserved release word
        store(prefix,bad_sync);
        invalid_park(head);
        bad_sync=sync;
        bad_sync[25]=1; // reserved rewind control
        store(prefix,bad_sync);
        reject(head);
        std::array<uint32_t,14> acquire_only{};
        std::copy_n(sync.begin()+8,8,acquire_only.begin());
        std::copy_n(sync.begin()+24,6,acquire_only.begin()+8);
        store(prefix,acquire_only);
        invalid_park(jump(prefix,acquire_only.size()));

        // No render wait or compute work may be consumed by a sync-only park.
        auto reject_wait=[&](bool dispatch) {
            std::vector<uint32_t> parts(sync.begin(),sync.begin()+8);
            if (dispatch) parts.insert(parts.end(),{0xc0031500,1,1,1,0x41});
            parts.insert(parts.end(),{0xc0021018,5,1,0});
            parts.insert(parts.end(),sync.begin()+24,sync.end());
            engine.write(prefix,{reinterpret_cast<const uint8_t*>(parts.data()),parts.size()*4});
            auto input=submit(jump(prefix,parts.size()));
            const auto linked=resolve(input);
            ScopedChainCompute compute{input,8};
            compute.dispatch.offset=8;
            ScopedWriteSet writes(engine,mappings,input,descriptor);
            const auto before=snapshot();
            auto unexpected=[](auto&&...) -> uint64_t { throw std::logic_error("unexpected_park_effect"); };
            try {
                stage_scoped_chain(input,linked,writes,unexpected,unexpected,unexpected,
                                   dispatch ? &compute : nullptr);
            } catch (const std::runtime_error& e) {
                check(e.what()==std::string_view(unsupported) && !writes.size() && snapshot()==before);
                return;
            }
            throw std::logic_error("accepted_wait_only_park");
        };
        reject_wait(false);
        reject_wait(true);

        auto reject_publication=[&](uint64_t destination,std::string_view reason,bool stale=false) {
            auto packets=sync;
            packets[19]=lo(destination);
            packets[20]=hi(destination);
            store(prefix,packets);
            auto input=submit(head);
            const auto linked=resolve(input);
            ScopedWriteSet writes(engine,mappings,input,descriptor);
            if (stale) store(prefix,0u);
            const auto before=snapshot();
            try {
                stage_scoped_chain(input,linked,writes,[] {return tick;},
                    [](auto&&...) { throw std::logic_error("unexpected_park_draw"); });
                writes.commit();
            } catch (const std::runtime_error& e) {
                check(reason==e.what() && snapshot()==before);
                return;
            }
            throw std::logic_error("accepted_invalid_park");
        };
        reject_publication(dcb,"scoped_write_input_alias");
        reject_publication(prefix,"scoped_write_command_alias");
        reject_publication(label+8,"stale_scoped_commands",true);

        store(prefix,sync);
        auto capture=submit(head);
        check(scoped_queue_work(capture,true)==ScopedQueueWork::chain);
        const auto park=resolve(capture);
        auto available=[&] { return scoped_rewind_ready(engine,mappings,park,capture); };
        check(park.rewind==prefix+24*4 && !available());
        const auto untouched=snapshot();
        ScopedWriteSet batch(engine,mappings,capture,descriptor);
        unsigned clocks=0, count=0;
        auto clock=[&] { return tick+clocks++; };
        auto draw=[&](auto packets,auto&,uint32_t handle,uint32_t index) {
            check(handle==5 && index==1 && packets.words.size()==3);
            ++count;
        };
        const auto prefix_result=stage_scoped_chain(capture,park,batch,clock,draw);
        check(!count && !prefix_result.handle && !prefix_result.sync.interrupt &&
              prefix_result.sync.releases==2 && prefix_result.sync.acquires==2 &&
              clocks==1 && batch.size()==2 && snapshot()==untouched);
        batch.commit();
        auto value=[&](uint64_t at) {
            std::array<uint8_t,8> bytes{};
            engine.read(at,bytes);
            return std::bit_cast<uint64_t>(bytes);
        };
        check(value(label)==tick && value(label+8)==7 && !available());
        // A release-only prefix cannot authorize a later render wait or flip.
        const std::array<uint32_t,18> wait_tail{
            0xc0064900,0x528,0x40010000,lo(label+24),hi(label+24),9,0,0,
            0xc0021018,5,1,0,0xc0005900,0,0xc0023f00,0,0,0x2f300000};
        auto reject_tail=[&](const auto& packets) {
            store(target,packets);
            store(park.rewind+8,jump(target,packets.size()));
            store(park.rewind+4,0x80000000u);
            auto input=capture;
            const auto linked=resume_scoped_chain(engine,mappings,park,input,descriptor);
            check(linked.continuation);
            ScopedWriteSet writes(engine,mappings,input,descriptor);
            const auto before=snapshot();
            unsigned callbacks=0;
            auto effect=[&](auto&&...) -> uint64_t { return ++callbacks; };
            try { stage_scoped_chain(input,linked,writes,effect,effect,effect); }
            catch (const std::runtime_error& e) {
                check(unsupported==std::string_view(e.what()) && snapshot()==before &&
                      !writes.size() && !callbacks);
                return;
            }
            throw std::logic_error("accepted_predraw_tail");
        };
        reject_tail(wait_tail);
        reject_tail(tail);
        reject_tail(acquire_only);
        store(park.rewind+4,0u);

        // Resume directly, through a second release, or through a bare
        // REWIND with no work of its own.
        auto prior=park;
        if (prefix==base+0x2600) {
            const std::array<uint32_t,14> releases{
                0xc0064900,0x528,0x40010000,lo(label+24),hi(label+24),9,0,0,
                0xc0005900,0,0xc0023f00,0,0,0x2f300000};
            store(prefix+0x200,releases);
            store(park.rewind+8,jump(prefix+0x200,releases.size()));
            store(park.rewind+4,0x80000000u);
            prior=resume_scoped_chain(engine,mappings,park,capture,descriptor);
            ScopedWriteSet middle(engine,mappings,capture,descriptor);
            const auto again=stage_scoped_chain(capture,prior,middle,clock,draw);
            check(prior.continuation && prior.rewind && !again.handle && !count &&
                  again.sync.releases==1 && middle.size()==1 && !value(label+24));
            middle.commit();
            check(value(label+24)==9 && value(label)==tick && value(label+8)==7);
        }
        if (prefix==base+0x3200) {
            const auto relay=prefix+0x200;
            const std::array<uint32_t,6> idle{0xc0005900,0,0xc0023f00,0,0,0x2f300000};
            store(relay,idle);
            reject_tail(std::array<uint32_t,8>{0xc0001000,0,0xc0005900,0,0xc0023f00,0,0,0x2f300000});
            // A bare terminal cannot hide work in a newly linked parent.
            for (auto packet : {0xc0004600u,0xc0001300u})
                reject_tail(std::array<uint32_t,6>{packet,0x407,0xc0023f00,lo(relay),hi(relay),0x2f300006});
            store(park.rewind+8,jump(relay,idle.size()));
            store(park.rewind+4,0x80000000u);
            prior=resume_scoped_chain(engine,mappings,park,capture,descriptor);
            check(prior.continuation && prior.rewind==relay);
            auto unexpected=[](auto&&...) -> uint64_t { throw std::logic_error("unexpected_relay_effect"); };
            const auto before=snapshot();
            // Even an empty journal must recheck its command snapshot.
            ScopedWriteSet stale(engine,mappings,capture,descriptor);
            stage_scoped_chain(capture,prior,stale,unexpected,unexpected,unexpected);
            store(relay+8,jump(target,4));
            try { stale.commit(); throw std::logic_error("accepted_stale_relay"); }
            catch (const std::runtime_error& e) { check(std::string_view(e.what())=="stale_scoped_commands"); }
            store(relay,idle);
            ScopedWriteSet empty(engine,mappings,capture,descriptor);
            const auto idle_result=stage_scoped_chain(capture,prior,empty,unexpected,unexpected,unexpected);
            check(!idle_result.handle && !idle_result.sync.releases && !idle_result.sync.acquires &&
                  !idle_result.sync.waits && !idle_result.sync.interrupt && !empty.size());
            empty.commit();
            check(snapshot()==before && !scoped_rewind_ready(engine,mappings,prior,capture));
            // A released relay cannot jump outside its owners or back
            // into the initial segment, even with a shorter extent.
            for (auto invalid : {jump(slot,4),jump(prefix,24)}) {
                store(relay+8,invalid);
                store(relay+4,0x80000000u);
                auto input=capture;
                try {
                    resume_scoped_chain(engine,mappings,prior,input,descriptor);
                    throw std::logic_error("accepted_invalid_relay_target");
                } catch (const std::runtime_error& e) {
                    check(std::string_view(e.what())=="invalid_scoped_rewind" && input==capture);
                }
            }
            store(relay,idle);
        }
        const std::array<uint32_t,17> finish{
            0xc0012d00,3,2,0xc004105c,5,1,1,9,0,
            0xc0064900,0x528,0x40010000,lo(label+16),hi(label+16),11,0,0};
        store(target,finish);
        store(prior.rewind+8,jump(target,finish.size()));
        check(!scoped_rewind_ready(engine,mappings,prior,capture));
        store(prior.rewind+4,0x80000000u);
        check(scoped_rewind_ready(engine,mappings,prior,capture));
        const auto next=resume_scoped_chain(engine,mappings,prior,capture,descriptor);
        ScopedWriteSet final(engine,mappings,capture,descriptor);
        const auto frame=stage_scoped_chain(capture,next,final,clock,draw);
        check(next.continuation && count==1 && clocks==1 && frame.handle==5 &&
              frame.sync.releases==1 && final.size()==1 && !value(label+16));
        final.commit();
        check(value(label)==tick && value(label+8)==7 && value(label+16)==11);
    }
}
}
