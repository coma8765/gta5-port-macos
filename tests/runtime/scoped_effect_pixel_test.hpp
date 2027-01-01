#pragma once
#include "scoped_chain_effect.hpp"
#include "scoped_effect_pixel.hpp"
#include "scoped_effect_raster.hpp"

namespace {
// gfx1010 Wave64. Interpolate attr0 into v[2:5], attr1.w into v6 and
// attr2/attr3 into v[8:11]/v[12:15]. Accumulate and pack in place.
constexpr auto adjusted_pixel_program() {
    return std::array<uint32_t,42>{
        0xbf800000,0xbefc0300,
        0xc8080000,0xc80c0100,0xc8100200,0xc8140300,0xc8180700,
        0xc8200800,0xc8240900,0xc8280a00,0xc82c0b00,
        0xc8300c00,0xc8340d00,0xc8380e00,0xc83c0f00,
        0xc8090001,0xc80d0101,0xc8110201,0xc8150301,0xc8190701,
        0xc8210801,0xc8250901,0xc8290a01,0xc82d0b01,
        0xc8310c01,0xc8350d01,0xc8390e01,0xc83d0f01,
        0xd51f8008,0x0202050c,0xd51f8009,0x0202070d,
        0xd51f800a,0x0202090e,0xd51f800b,0x02020b0f,
        0x10160d0b,0x5e101308,0x5e14170a,0xf8001c0f,0x0a08,0xbf810000};
}

// Three separate float4 streams, gathered in nonconsecutive order.
// Every vertex has zero alpha product, but interior samples do not.
void test_chain_alpha_draw(std::span<const uint8_t> ps) {
    using W = uint32_t;
    std::array<W,20> vs{
        0xbefc03ff,0x1003,0xbf900009,0xbefe0481,0xf8000941,0,0xbefe0487,
        0xe00c2000,0x80020105,0xe00c2000,0x80030805,0xe00c2000,0x80040c05,
        0xf80008cf,0x04030201,0xf800020f,0x0b0a0908,0xf800021f,0x0f0e0d0c,0xbf810000};
    auto surface=gpu::rgba_tiles(0x800000,4,4);
    std::map<W,W> cx{{0x1b3,2},{0x1b4,2},{0x1c2,1},{0x204,0x80000},
                     {0x205,0x1000248},{0x1e0,0x65010504}};
    ChainDraw draw{};
    draw.raster={0,0,4,4,0,0,4,4,gpu::BlendMode::disabled,3,0};
    draw.scissor={0,0,4,4};
    draw.vertex_count=12;
    draw.vertex={0x10000,16<<16,4,0x4dfac,0x20000,16<<16,4,0x4dfac,0x30000,16<<16,4,0x4dfac};
    draw.input_count=2;
    draw.interpolants[1]=1;
    std::array<W,3> ids{2,0,3};
    draw.ids=ids;
    using Vec=std::array<float,4>;
    std::array<Vec,4> positions{{{1,1,0,1},{},{-1,1,0,1},{-1,-1,0,1}}};
    auto input=[&](uint64_t at,size_t bytes) {
        const auto i=(at&65535)/16, stream=at>>16;
        check(bytes==16 && i<4 && i!=1 && stream>=1 && stream<=3);
        const Vec value = stream==1 ? positions[i] :
            stream==2 ? Vec{1,0,0,float(i==2)} : Vec{0,0,0,float(i!=2)};
        return std::bit_cast<std::array<uint8_t,16>>(value);
    };
    std::vector<uint8_t> pixels(surface.size);
    unsigned writes=0;
    uint64_t remaining=1ull<<32;
    auto run=[&] {
        stage_chain_alpha(cx,draw,std::bit_cast<std::array<uint8_t,sizeof(vs)>>(vs),
            ps,input,surface,remaining,[&] { ++writes; return std::span(pixels); });
    };
    run();
    const auto offset=gpu::guest_surface_offset(surface,1,0);
    check(writes==1 && pixels[offset]==64 && pixels[offset+3]==64);
    auto reject=[&](W& field,W value) {
        const auto saved=field;
        field=value;
        bool failed=false;
        try { run(); } catch (const std::runtime_error&) { failed=true; }
        field=saved;
        check(failed && writes==1);
    };
    reject(cx[0x1e0],0x65010501); // premultiplied RGB
    reject(cx[0x205],0x1000249); // culling
    reject(cx[0x1b4],0x20);
    reject(draw.interpolants[1],0);
    reject(draw.pixel_count,2);
    reject(vs[17],0xf8000213); // no second alpha
    reject(ids.back(),4); // last index beyond all three views

    // The product of two varying red channels is zero at each vertex.
    // At (1,0) both planes equal 0.5. Clamp alpha to 1 BEFORE multiplying
    // by 0.5 opacity. This also exercises both ends of the RGB clamp.
    {
        const auto ps4=adjusted_pixel_program();
        std::array<W,28> vs4{
            0xbefc03ff,0x1003,0xbf900009,0xbefe0481,0xf8000941,0,0xbefe0487,
            0xe00c2000,0x80020105,0xe00c2000,0x80030805,0xe00c2000,0x80040c05,
            0xe00c2000,0x80051005,0xe00c2000,0x80061405,
            0xf80008cf,0x04030201,0xf800020f,0x0b0a0908,0xf800021f,0x0f0e0d0c,
            0xf800022f,0x13121110,0xf800023f,0x17161514,0xbf810000};
        auto adjusted=draw;
        adjusted.input_count=4;
        adjusted.interpolants={0,1,2,3};
        adjusted.vertex_count=20;
        adjusted.vertex[12]=0x40000;
        adjusted.vertex[16]=0x50000;
        for (unsigned base : {12,16}) {
            adjusted.vertex[base+1]=16<<16;
            adjusted.vertex[base+2]=4;
            adjusted.vertex[base+3]=0x4dfac;
        }
        float bias=-.5f;
        auto read=[&](uint64_t at,size_t n) {
            const auto i=(at&65535)/16, stream=at>>16;
            check(n==16 && i<4 && i!=1 && stream>=1 && stream<=5);
            const Vec value = stream==1 ? positions[i] :
                stream==2 ? Vec{float(i==2),.25f,1,1} :
                stream==3 ? Vec{0,0,0,.5f} :
                stream==4 ? Vec{0,bias,0,0} : Vec{float(i!=2),1,2,2};
            return std::bit_cast<std::array<uint8_t,16>>(value);
        };
        std::vector<uint8_t> target(surface.size);
        unsigned staged=0;
        auto render=[&] {
            stage_chain_alpha(cx,adjusted,std::bit_cast<std::array<uint8_t,sizeof(vs4)>>(vs4),
                std::bit_cast<std::array<uint8_t,sizeof(ps4)>>(ps4),read,surface,remaining,
                [&]{++staged; return std::span(target);});
        };
        render();
        check(staged==1 && target[offset]==32 && !target[offset+1] &&
              target[offset+2]==128 && target[offset+3]==128);
        auto invalid=[&] {
            bool failed=false;
            try { render(); } catch (const std::runtime_error&) { failed=true; }
            check(failed && staged==1);
        };
        std::swap(adjusted.interpolants[2],adjusted.interpolants[3]);
        invalid();
        std::swap(adjusted.interpolants[2],adjusted.interpolants[3]);
        vs4[25]=0xf800022f;
        invalid();
        vs4[25]=0xf800023f;
        bias=std::numeric_limits<float>::infinity();
        invalid();
    }

    // Previously 65 * 64 MiB exceeded the 4 GiB budget, even with a
    // one-tile scissor. Verify exact exhaustion and no write on failure.
    surface=gpu::rgba_tiles(0x800000,4096,4096);
    pixels.assign(surface.size,0);
    std::vector<W> list;
    for (unsigned i=0;i<65;++i) list.insert(list.end(),ids.begin(),ids.end());
    draw.ids=list;
    draw.raster.vertex_count=list.size();
    draw.raster.width=draw.raster.height=4096;
    draw.scissor={0,0,4096,4096};
    auto exhausted=[&](uint64_t budget) {
        remaining=budget;
        bool failed=false;
        try { run(); }
        catch (const std::runtime_error& e) {
            failed=std::string_view(e.what())=="unsupported_scoped_chain_alpha";
        }
        check(failed && remaining==budget && writes==1);
    };
    exhausted(1ull<<32); // full-screen lists still pay the full amount
    draw.scissor={0,0,4,4};
    const uint64_t exact=surface.size+64ull*65536;
    exhausted(exact-1);
    draw.raster.width=draw.raster.height=4;
    remaining=exact;
    run();
    check(!remaining && writes==2);
    // All 65 layers use quarter alpha at this pixel. UNORM8 rounding
    // after each pass converges to a near-opaque red.
    const auto red=gpu::guest_surface_offset(surface,1,0);
    check(pixels[red]>=253 && pixels[red+3]==pixels[red] && !pixels[red+1]);

    // Two draws in one chain share the same running balance.
    remaining=exact+surface.size-1;
    run();
    check(writes==3 && remaining==surface.size-1);
    draw.raster.vertex_count=3;
    draw.ids=ids;
    bool refused=false;
    try { run(); } catch (const std::runtime_error& e) {
        refused=std::string_view(e.what())=="unsupported_scoped_chain_alpha";
    }
    check(refused && writes==3 && remaining==surface.size-1);
}

void test_chain_alpha_pixel() {
    using W = uint32_t;
    auto p1=[](W dst,W component) { return 0xc8000000u | (dst<<18) | (component<<8); };
    auto p2=[&](W dst,W component) { return p1(dst,component) | 0x10001; };
    auto mul=[](W dst,W x,W y) { return 0x10000100u | (dst<<17) | (y<<9) | x; };
    auto pack=[](W dst,W x,W y) { return 0x5e000100u | (dst<<17) | (y<<9) | x; };
    auto program=[&](std::array<W,5> regs,bool reverse) {
        const auto [r,g,b,a,w]=regs;
        return std::array<W,20>{
            0xbfa00001,0xbefc0300,
            p1(r,0),p1(g,1),p1(b,2),p1(a,3),p1(w,7),
            p2(r,0),p2(g,1),p2(b,2),p2(a,3),p2(w,7),
            0xbf8cc07f,0xbf800000,reverse ? mul(a,w,a) : mul(a,a,w),
            pack(r,r,g),pack(b,b,a),0xf8001c0f,r|(b<<8),0xbf810000};
    };
    auto validate=[](const auto& code,bool adjusted=false) {
        scoped_detail::validate_chain_alpha_pixel(std::bit_cast<std::array<uint8_t,sizeof(code)>>(code),adjusted);
    };
    const auto code=program({2,3,4,5,6},false);
    validate(code);
    test_chain_alpha_draw(std::bit_cast<std::array<uint8_t,sizeof(code)>>(code));
    validate(program({13,7,31,8,0},true)); // v0 reused on its last barycentric read
    auto invalid=[&](const auto& bad,bool adjusted) {
        try { validate(bad,adjusted); }
        catch (const std::runtime_error& e) {
            check(std::string_view(e.what())=="unsupported_scoped_chain_alpha_pixel");
            return;
        }
        throw std::runtime_error("invalid_chain_alpha_pixel_accepted");
    };
    auto reject=[&](size_t at,W word) {
        auto bad=code;
        bad[at]=word;
        invalid(bad,false);
    };
    reject(1,0xbefc0302); // primitive mask must be s0
    reject(2,p1(0,0)); // clobber barycentric x
    reject(3,p1(1,1)); // clobber barycentric y
    reject(4,p1(3,2)); // overwrite green before its second phase
    reject(6,p1(6,4)); // attr1.x
    reject(7,p2(2,1)); // mismatched phases
    reject(11,0xbf800000); // missing attr1.w second phase
    reject(13,0xf40c0000); // load
    reject(14,0xbf800000);
    reject(14,mul(5,4,6));
    reject(14,code[14]&~256u); // scalar operand
    reject(15,pack(2,3,2));
    reject(16,pack(2,4,5)); // clobber packed RG
    reject(17,code[17]^0x800); // missing DONE
    reject(18,0x204); // reversed export
    reject(19,0xbf800000);

    const auto adjusted=adjusted_pixel_program();
    validate(adjusted,true);
    invalid(adjusted,false);
    invalid(code,true);
    auto swapped=adjusted;
    swapped[29]=0x00021902; // v2 * v12 with unused SRC2 encoded as zero
    swapped[36]=mul(6,6,11);
    swapped[38]=pack(10,10,6);
    validate(swapped,true);
    auto refuse=[&](size_t at,W word) {
        auto bad=adjusted;
        bad[at]=word;
        invalid(bad,true);
    };
    refuse(11,p1(8,12)); // overwrite the accumulator's partial value
    refuse(27,p2(15,14));
    refuse(28,0xd51f8009); // wrong accumulator channel
    refuse(28,0xd51f800c); // accumulator aliases a multiplicand
    refuse(28,0xd51f0008); // missing CLAMP
    refuse(28,0xd52b8008); // fused MAC
    refuse(28,0xd51f8108); // ABS
    refuse(29,0x2202050c); // NEG
    refuse(29,0x0a02050c); // output scale
    refuse(29,0x0206050c); // unexpected SRC2
    refuse(29,0x0202050d); // attr3.y instead of attr3.x
    refuse(29,0x0202040c); // scalar source
    refuse(37,pack(8,2,3)); // bypass adjusted RG
    auto early=adjusted;
    early[34]=mul(5,5,6);
    early[35]=adjusted[34];
    early[36]=adjusted[35];
    invalid(early,true); // alpha multiplication before the clamp
}

void test_scoped_effect_pixel() {
    test_chain_alpha_pixel();
    // Synthetic pixel program: load a float4 through an indirect pointer,
    // multiply interpolated attr0 by that factor and export packed RGBA.
    std::array<uint32_t,24> program{
        0xbefc0302,0xf4041a80,0xfa000000,0xbf8cc07f,
        0xf4080035,0xfa000020,0xbf8cc07f,
        0xc8080000,0xc80c0100,0xc8100200,0xc8140300,
        0xc8090001,0xc80d0101,0xc8110201,0xc8150301,
        0x10040400,0x10060601,0x10080802,0x100a0a03,
        0x5e000702,0x5e020b04,0xf8001c0f,0x100,0xbf810000};
    constexpr uint64_t user=0x1234000000, constants=0x9876000000;
    std::array<float,4> factors{.25f,.5f,.75f,1.f};
    bool truncated=false;
    unsigned loads=0;
    auto input=[&](uint64_t address,size_t count) {
        ++loads;
        if (address==user) {
            check(count==8);
            const auto bytes=std::bit_cast<std::array<uint8_t,8>>(constants);
            return std::vector<uint8_t>(bytes.begin(),bytes.end());
        }
        check(address==constants+32 && count==16);
        const auto bytes=std::bit_cast<std::array<uint8_t,16>>(factors);
        return std::vector<uint8_t>(bytes.begin(),bytes.end()-truncated);
    };
    auto decode=[&] {
        const auto code=std::bit_cast<std::array<uint8_t,sizeof(program)>>(program);
        return scoped_detail::decode_effect_pixel(code,user,input);
    };
    const auto result=decode();
    check(loads==2 && !result.textured && result.factor==factors);
    auto reject=[&] {
        try { decode(); }
        catch (const std::runtime_error& e) {
            check(std::string_view(e.what())=="unsupported_scoped_effect_pixel");
            return;
        }
        throw std::runtime_error("invalid_effect_pixel_accepted");
    };
    truncated=true;
    reject();
    truncated=false;
    factors[1]=std::numeric_limits<float>::infinity();
    reject();
    factors[1]=.5f;
    program[7]|=0x400; // undeclared second attribute
    reject();
    program[7]&=~0x400u;
    program.back()=0xbf800000;
    reject();

    // A separate sample path consumes attr1.xy and modulates attr0.
    std::vector<uint32_t> sample{
        0xbefc0302,0xf40c0000,0xfa000000,0xbf8cc07f,
        0xbe8a04ff,0x0af00000,0xb0080400,0x92098c8c,0xbeea047e,0xbefe0a7e,
        0xc8180400,0xc81c0500,0xc8190401,0xc81d0501,
        0xf0800f09,0x00400806,0xbefe046a,0xbf8c3f70};
    sample.insert(sample.end(),program.begin()+7,program.begin()+15);
    for (unsigned j=0;j<4;++j) sample.push_back(program[15+j]+0x108);
    sample.insert(sample.end(),program.begin()+19,program.end()-1);
    sample.push_back(0xbf810000);
    const std::array<uint32_t,8> image{17,18,19,20,21,22,23,24};
    auto textured=[&] {
        auto descriptor=[&](uint64_t address,size_t n) {
            check(address==user && n==sizeof(image));
            const auto bytes=std::bit_cast<std::array<uint8_t,32>>(image);
            return std::vector<uint8_t>(bytes.begin(),bytes.end());
        };
        return scoped_detail::decode_effect_pixel(
            {reinterpret_cast<const uint8_t*>(sample.data()),sample.size()*4},user,descriptor);
    };
    const auto sampled=textured();
    check(sampled.textured && sampled.image==image);
    sample[15]++; // invalid UV pair
    try { textured(); }
    catch (const std::runtime_error& e) {
        check(std::string_view(e.what())=="unsupported_scoped_effect_pixel");
        return;
    }
    throw std::runtime_error("invalid_effect_uv_accepted");
}
}

namespace {
void test_scoped_effect_raster() {
    const auto surface=gpu::rgba_tiles(0x800000,129,3);
    std::vector<uint8_t> pixels(surface.size,64);
    const auto prior=pixels;
    std::map<uint32_t,uint32_t> regs{{0x205,0x100024a},{0x204,0x80000},{0x1e0,0x20010001}};
    std::array<scoped_detail::ScopedEffectVertex,3> corners{};
    for (unsigned i=0;i<3;++i) {
        const float u=i==2, v=i!=0;
        corners[i]={{2*u-1,1-2*v,0,1},{1,1,1,1},{u,v}};
    }
    scoped_detail::EffectPixel pixel;
    pixel.factor={.25f,.5f,.75f,1.f};
    unsigned samples=0;
    std::vector<uint8_t> texture(surface.size);
    auto draw=[&] {
        auto input=[&](uint64_t at,size_t bytes) {
            check(at==0x900000 && bytes==texture.size());
            ++samples;
            return texture;
        };
        scoped_detail::raster_effect(corners,pixel,regs,input,surface,pixels);
    };
    corners[1].position[2]=corners[2].position[2]=-2;
    draw();
    check(pixels==prior);
    corners[1].position[2]=corners[2].position[2]=0;
    auto expected=prior;
    auto color=[&](unsigned x,unsigned y,std::array<uint8_t,4> rgba) {
        std::memcpy(expected.data()+gpu::guest_surface_offset(surface,x,y),rgba.data(),4);
    };
    for (unsigned y=0;y<surface.height;++y)
        for (unsigned x=0;x<surface.width;++x) color(x,y,{64,128,191,255});
    draw();
    check(!samples && pixels==expected);
    // Compare all bytes against an independent texel address calculation.
    // Exercise full tiles, partial columns and rows, and tile rows cut by
    // both depth planes. Nonuniform padding catches over-wide stores.
    auto verify_solid=[&](unsigned width,unsigned height,float top,float bottom,
                           std::array<float,4> factor,std::array<uint8_t,4> rgba) {
        const auto target=gpu::rgba_tiles(0xa00000,width,height);
        std::vector<uint8_t> bytes(target.size);
        for (size_t i=0;i<bytes.size();++i) bytes[i]=uint8_t(i*17+i/256);
        auto reference=bytes;
        auto vertices=corners;
        vertices[0].position[2]=top;
        vertices[1].position[2]=vertices[2].position[2]=bottom;
        for (unsigned y=0;y<height;++y) {
            const double depth=top+(double(bottom)-top)*((y+.5)/height);
            if (depth<0 || depth>1) continue;
            for (unsigned x=0;x<width;++x)
                std::memcpy(reference.data()+gpu::guest_surface_offset(target,x,y),rgba.data(),4);
        }
        auto no_texture=[](uint64_t,size_t) -> std::span<const uint8_t> {
            throw std::logic_error("flat_effect_queried_texture");
        };
        scoped_detail::raster_effect(vertices,{factor},regs,no_texture,target,bytes);
        check(bytes==reference);
    };
    verify_solid(256,128,0,1,{0,0,0,0},{0,0,0,0});
    verify_solid(259,259,1,0,{1,.5f,.25f,.75f},{255,128,64,191});
    verify_solid(131,512,-.5f,1.5f,{.25f,.25f,.25f,.25f},{64,64,64,64});
    verify_solid(257,384,1.25f,-.25f,{.75f,0,1,0},{191,0,255,0});
    // Exercise inclusive pixel centers exactly at z=0 and z=1.
    verify_solid(129,256,-1.f/256,1.f-1.f/256,{0,1,0,.5f},{0,255,0,128});
    verify_solid(129,256,1.f+1.f/256,1.f/256,{0,1,0,.5f},{0,255,0,128});
    // A single opaque texel in a transparent image changes one pixel
    // in the second tile. Preserve the destination and all row padding.
    regs[0x1e0]=0x65010501;
    pixel.textured=true;
    pixel.image={0x9000,0x03800000,32|(2<<14),0x91b00fac,0,0x700000,0,0};
    auto offset=gpu::guest_surface_offset(surface,128,1);
    texture[offset+1]=texture[offset+3]=255;
    color(128,1,{0,128,0,255});
    draw();
    check(samples==1 && pixels==expected);
    corners[2].uv[0]=0;
    try { draw(); }
    catch (const std::runtime_error& e) {
        check(std::string_view(e.what())=="unsupported_scoped_effect_raster");
        check(samples==1 && pixels==expected);
        return;
    }
    throw std::runtime_error("invalid_effect_rectangle_accepted");
}
}
