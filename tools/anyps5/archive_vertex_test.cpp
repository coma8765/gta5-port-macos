#include "archive_vertex.hpp"
#include "archive_vertex_counter_link.hpp"
#include "archive_sample_view.hpp"
#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <string_view>
#include <vector>

namespace {
using Word = std::uint32_t;
using Code = std::vector<Word>;

// Generate an independent register allocation and issue order for the
// count extraction and position arithmetic.
Code fixture(Word temp, Word mask) {
    Code code;
    auto sop = [&](Word op, Word dst, Word x, Word y) {
        code.push_back(op | (dst << 16) | (y << 8) | x);
    };
    sop(0x87000000, temp, 3, 255); // vertices
    code.push_back(255);
    sop(0x93800000, temp+1, 3, 255); // primitives
    code.push_back((8u << 16) | 8u);
    sop(0x8f000000, temp+2, temp+1, 128+12);
    sop(0x88000000, 124, temp+2, temp);
    code.push_back(0xbf900000 | 9); // GS_ALLOC_REQ
    sop(0x81800000, temp+2, 128+64, temp+1);
    sop(0x90800000, 126, 193, temp+2);
    code.insert(code.end(), {0xf8000801u | (20u << 4), 0u});
    code.push_back(0xbf8cff0f);
    sop(0x81800000, temp+2, 128+64, temp);
    sop(0x90800000, 126, 193, temp+2);
    code.push_back(0x36000000 | (6u << 17) | (5u << 9) | (128+mask));
    code.push_back(0x2c000000 | (7u << 17) | (5u << 9) | (128+3));
    for (Word dst : {6u, 7u}) code.push_back(0x7e000c00 | (dst << 17) | (256+dst));
    code.push_back(0x7e000200 | (8u << 17) | 242); // 1.0
    code.push_back(0xd5410000 | 9);
    code.push_back(244u | (262u << 9) | (243u << 18));
    code.push_back(0xf800080f | (12u << 4));
    code.push_back(9u | (7u << 8) | (6u << 16) | (8u << 24));
    code.push_back(0xbf810000);
    return code;
}

std::string translate(const Code& code) {
    return archive_graphics::vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code)).source;
}

void reject(Code code, unsigned offset, Word change) {
    code.at(offset) ^= change;
    try {
        (void)translate(code);
    } catch (const std::invalid_argument&) { // decoder rejects some VOP3 modifiers
        return;
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error("accepted malformed fixture at " + std::to_string(offset));
}

void volume_sample() {
    using namespace archive_graphics;
    constexpr Word rgb = 0xf09c0710, binding = 0x00820504; // s8:15, s16:19
    auto code = fixture(20,7); // keep s8:19 intact
    // XYZ = (0, 0.5, 1). The result overwrites Y and Z after reading both.
    code.insert(code.begin()+14,{0x7e080280,0x7e0a02f0,0x7e0c02f2,rgb,binding,
                                0xbf8c3f70,0x7e0a0305,0x7e0c0306,0x7e0e0307});
    const auto stage = vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
    if (stage.samples.size() != 1 || stage.samples[0] != Sample{{-1,0},{-1,8},true})
        throw std::runtime_error("incorrect volume descriptors");
    for (auto part : {"texture3d<float> image0 [[texture(0)]]", "sampler state0 [[sampler(0)]]",
                      "r0 = 0u;", "r1 = 1056964608u;", "r2 = 1065353216u;",
                      "image0.sample(state0, float3(as_type<float>(r0), as_type<float>(r1), as_type<float>(r2)), level(0.0f))",
                      "r3 = as_type<uint>(texel68.x)", "r4 = as_type<uint>(texel68.y)",
                      "r5 = as_type<uint>(texel68.z)"})
        if (!stage.source.contains(part)) throw std::runtime_error(part);
    std::array<Word,12> user{0x10,0x43800012,0x80004000,0xa0000fac,1,0,0,0,
                             0x92,0,0x01000000,0};
    std::array<uint8_t,1024> bytes{};
    bytes[768] = 91; // nearest, clamp to edge in a padded 2x2x2 view
    std::array memory{ps5::gpu::Snapshot{0x120000001000,bytes}};
    auto resolve = [&] { return resolve_sample(stage.samples[0],stage.reads,{},user,memory); };
    const auto view = resolve();
    if (view.depth != 2 || view.image.bytes[view.slice_bytes()+view.image.row_bytes] != 91)
        throw std::runtime_error("incorrect volume slice");
    for (unsigned index : {1,3,8}) { // format, dimension, sampler
        const Word original = user[index];
        user[index] ^= index == 1 ? 1u << 20 : index == 3 ? 1u << 28 : 1u;
        bool rejected = false;
        try { (void)resolve(); } catch (const ps5::gpu::Error&) { rejected = true; }
        user[index] = original;
        if (!rejected) throw std::runtime_error("accepted unknown volume view");
    }
    auto planar = code;
    planar[17] = 0xf09c0708;
    if (!translate(planar).contains("image0.sample(state0, float2(as_type<float>(r0), as_type<float>(r1)), level(0.0f))"))
        throw std::runtime_error("changed 2D sample");
    for (Word op : {0xf0800710u,0xf0900710u,0xf09c0f10u,0xf09c0718u,0xf09c1710u})
        reject(code,17,rgb ^ op);
    reject(code,18,1u << 26);
    reject(code,18,binding ^ 0x00620504u); // overlap
    reject(code,19,1); // read before retirement
    for (Word replacement : {0xbf800000u,0xbe880380u,0xbe900380u}) {
        auto bad = code;
        if (replacement == 0xbf800000) bad[16] = replacement; // missing Z
        else bad.insert(bad.begin()+17,replacement); // stale image or sampler
        reject(bad,17,0);
    }
}

void scalar_sdwa_ashr() {
    // s9 is independent of v9, even when v9 also holds the count.
    constexpr Word shift = 0x300000f9u | (9u << 17) | (9u << 9);
    constexpr Word flags = 0x86060600u;
    auto generate = [](Word value, Word count, Word src) {
        auto code = fixture(16,7);
        code.insert(code.end()-3, {0xbe8903ffu,value,0x7e0002ffu | (src << 17),count,
                                   shift,flags | src});
        return code;
    };
    for (Word src : {9u,10u}) {
        for (auto [value,count] : {std::pair{0x80000000u,0u},std::pair{0xfffffffdu,1u},
                                  std::pair{0x7fffffffu,31u},std::pair{0xffffffffu,32u},
                                  std::pair{0x80000000u,33u},std::pair{0x80000000u,0xffffffffu}}) {
            const auto msl = translate(generate(value,count,src));
            const auto expected = "uint r6 = " + std::to_string(count) + "u;\n"
                "    uint r7 = as_type<uint>(as_type<int>(" + std::to_string(value) + "u) >> (r6 & 31u));";
            if (!msl.contains(expected) || !msl.contains("float4(as_type<float>(r7),"))
                throw std::runtime_error("incorrect primitive arithmetic right shift");
        }
    }
    auto code = generate(1,2,9);
    const auto mod = unsigned(code.size()-4);
    for (unsigned bit = 8; bit < 32; ++bit) reject(code,mod,1u << bit);
    reject(code,mod,9u ^ 40u); // undefined count
    for (Word bad : {40u,106u,128u}) // undefined scalar, VCC, inline
        reject(code,mod-1,(9u ^ bad) << 9);
    auto plain = code;
    plain[mod-1] = (shift & ~511u) | 265u; // plain VOP2 with two vectors
    plain.erase(plain.begin()+mod);
    reject(plain,mod-1,0);
    auto vop3 = code;
    vop3[mod-1] = 0xd5180009u;
    vop3[mod] = 265u | (9u << 9);
    reject(vop3,mod-1,0);

    // Read s42 from a four-word scalar buffer load only after its wait.
    auto load = fixture(16,7);
    load.insert(load.end()-3,{0xf4280006u | (40u << 6),0xfa000000u,0xbf8cc07fu,
                              0x301200f9u | (42u << 9),flags | 5u});
    if (!translate(load).contains("as_type<uint>(as_type<int>(b4[2]) >> (id & 31u))"))
        throw std::runtime_error("incorrect scalar buffer shift value");
    std::rotate(load.end()-6,load.end()-5,load.end()-3);
    reject(load,unsigned(load.size()-6),0);
}

void scalar_sdwa_min() {
    // Write v9 over a previous result while reading the independent s9.
    constexpr Word min = 0x1e0000f9u | (9u << 17);
    auto fixture_min = [](Word x, Word y, Word lhs, Word rhs) {
        auto code = fixture(16,7);
        code.insert(code.end()-3, {0xbe8903ffu,x,0xbe8a03ffu,y,
                                   min | (rhs << 9),0x86860600u | lhs});
        return code;
    };
    for (auto [x,y] : {std::pair{0xc0000000u,0x3f800000u}, // -2, 1
                       std::pair{0x7fc00001u,0x40800000u}, // qNaN, 4
                       std::pair{0x80000000u,0u}}) {       // -0, +0
        for (auto [lhs,rhs] : {std::pair{9u,10u},std::pair{10u,9u}}) {
            const auto src = translate(fixture_min(x,y,lhs,rhs));
            const auto expected = "uint r6 = as_type<uint>(fmin(as_type<float>(" +
                std::to_string(lhs == 9 ? x : y) + "u), as_type<float>(" +
                std::to_string(rhs == 9 ? x : y) + "u)));";
            if (!src.contains(expected) || !src.contains("float4(as_type<float>(r6),"))
                throw std::runtime_error("incorrect scalar SDWA minimum");
        }
    }
    const auto code = fixture_min(1,2,9,9); // both operands alias
    if (!translate(code).contains("fmin(as_type<float>(1u), as_type<float>(1u))"))
        throw std::runtime_error("lost aliased minimum source");
    const auto mod = unsigned(code.size()-4);
    auto plain = code;
    plain[mod-1] = 0x1e120000u | (9u << 9) | 9u; // v9 = min(s9, v9)
    plain.erase(plain.begin()+mod);
    if (!translate(plain).contains("fmin(as_type<float>(1u), as_type<float>(r5))"))
        throw std::runtime_error("changed plain minimum");

    // Flip each selector, modifier, reserved bit and SGPR flag separately.
    for (unsigned bit = 8; bit < 32; ++bit) reject(code,mod,1u << bit);
    for (Word bad : {40u,106u,128u,255u}) { // undefined, VCC, inline, literal
        reject(code,mod,9u ^ bad);
        reject(code,mod-1,(9u ^ bad) << 9);
    }

    // A scalar buffer result must be ready in either operand position.
    for (auto [lhs,rhs] : {std::pair{9u,40u},std::pair{40u,9u}}) {
        auto load = fixture_min(1,2,lhs,rhs);
        load.insert(load.begin()+mod-1,{0xf4200006u | (40u << 6),0xfa000000u,0xbf8cc07fu});
        (void)translate(load);
        // Move the wait after the minimum so no load is pending at export.
        std::rotate(load.begin()+mod+1,load.begin()+mod+2,load.begin()+mod+4);
        reject(load,mod+1,0);
    }

    // Keep the s9/v9 overlap. Overwrite VCC_LO again before exporting v9.
    auto vcc_min = [&](Word x, Word y) {
        auto words = fixture_min(x,y,9,106);
        words[mod-3] = 0xbeea03ffu;
        words.insert(words.end()-3,0xbeea0381u);
        return words;
    };
    constexpr Word neg_two = 0xc0000000, one = 0x3f800000, minus_zero = 0x80000000;
    constexpr Word inf = 0x7f800000, neg_inf = 0xff800000, nan = 0x7fc00001;
    struct Minimum { Word x, y, result; };
    for (auto [x,y,result] : {Minimum{neg_two,one,neg_two}, Minimum{one,one,one},
                              Minimum{minus_zero,0,minus_zero}, Minimum{inf,one,one},
                              Minimum{neg_inf,inf,neg_inf}, Minimum{one,nan,one},
                              Minimum{nan,nan+1,nan}}) {
        for (auto [lhs,rhs] : {std::pair{x,y},std::pair{y,x}}) {
            const auto src = translate(vcc_min(lhs,rhs));
            const auto start = src.find("uint r6 = ");
            unsigned a, b;
            int end = 0;
            if (start == std::string::npos ||
                std::sscanf(src.c_str()+start,
                            "uint r6 = as_type<uint>(fmin(as_type<float>(%uu), as_type<float>(%uu)));%n",
                            &a,&b,&end) != 2 || !end || a != lhs || b != rhs ||
                !src.contains("float4(as_type<float>(r6),"))
                throw std::runtime_error("incorrect VCC minimum operands or export");
            const float value = std::fmin(std::bit_cast<float>(a),std::bit_cast<float>(b));
            if (result == nan ? !std::isnan(value) : std::bit_cast<Word>(value) != result)
                throw std::runtime_error("incorrect VCC minimum result");
        }
    }
    auto low = vcc_min(1,2);
    for (unsigned bit = 8; bit < 32; ++bit) reject(low,mod,1u << bit);
    low.insert(low.begin()+mod-1,0xbeeb0381u); // high is defined too
    reject(low,mod,(106u ^ 107u) << 9);
    reject(low,mod+1,9u ^ 106u); // two VCC sources
    reject(low,mod+1,9u ^ 40u);  // missing first source
    low[mod] = min | (9u << 9);
    reject(low,mod+1,9u ^ 106u); // VCC in the first slot
}

void parameter_exports() {
    using namespace archive_graphics;
    ShaderRecompiler::RdnaInstructionDecoder decoder;
    auto code = fixture(9,7);
    // PARAM1.xy = (v6,v7). Disabled ZW name undefined registers.
    code.insert(code.end()-1, {0xf8000213u, 0xfffe0706u});
    const auto xy = vertex_msl(decoder.Decode(code));
    if (xy.varyings != std::array<unsigned,32>{0,3} ||
        !xy.source.contains("attr1 [[user(locn1)]]") ||
        !xy.source.contains("float4(as_type<float>(r2), as_type<float>(r3), 0.0f, 0.0f)"))
        throw std::runtime_error("incorrect XY parameter");
    auto full = code;
    full[23] = 0xf800021fu;
    full[24] = 0x09080706u;
    const auto rgba = vertex_msl(decoder.Decode(full));
    if (rgba.varyings != std::array<unsigned,32>{0,15} ||
        !rgba.source.contains("float4(as_type<float>(r2), as_type<float>(r3), as_type<float>(r4), as_type<float>(r5))"))
        throw std::runtime_error("incorrect full parameter");

    // PARAM2 snapshots v9, v6, v8 before a load replaces v8:v9. PARAM0
    // then reads the new values. Only PARAM0 supplies W.
    auto three = fixture(16,7);
    three.insert(three.end()-1, {0xf8000227,0xff080609,0xe0042004,0x80030809,
                                 0xbf8c3f70,0xf800020f,0x06090708});
    const auto xyz = vertex_msl(decoder.Decode(three));
    if (xyz.varyings != std::array<unsigned,32>{15,0,7} ||
        !xyz.source.contains("attr2 [[user(locn2)]];\n    float4 attr0 [[user(locn0)]]") ||
        !xyz.source.contains("float4(as_type<float>(r5), as_type<float>(r2), as_type<float>(r4), 0.0f), "
                             "float4(as_type<float>(word100_0), as_type<float>(r3), as_type<float>(word100_1), as_type<float>(r2))"))
        throw std::runtime_error("incorrect XYZ parameter snapshot");
    for (unsigned lane = 0; lane < 3; ++lane)
        reject(three,24,0x80u << (8*lane)); // undefined enabled source
    reject(three,23,0x400); // compressed
    reject(three,23,0x800); // last
    reject(three,23,0x1000); // valid mask
    reject(three,28,0x20); // duplicate PARAM2
    for (Word mask = 0; mask < 16; ++mask)
        if (mask != 3 && mask != 7 && mask != 15)
            reject(full,23,15 ^ mask); // all four sources defined

    // Move the wait past PARAM0. Only disabled W may name a pending result.
    std::rotate(three.begin()+27,three.begin()+28,three.end()-1);
    three[27] = 0xf8000207;
    three[28] = 0x09070605;
    (void)translate(three);
    for (unsigned lane = 0; lane < 3; ++lane)
        reject(three,28,((5u+lane) ^ 9u) << (8*lane));

    // Route flat pixel input 0 and fetch one component at a time.
    auto consume = [&](const MetalStage& stage, Word route, Word channel, bool expected) {
        PixelRequest request;
        request.formats = 9;
        request.linked = true;
        request.attributes = 1;
        request.routes[0] = route;
        request.vertex_masks = stage.varyings;
        Code pixel{0xbefc0300, 0xc8020002u | (channel << 8), 0xf800180f, 0, 0xbf810000};
        try {
            const auto ps = pixel_msl(decoder.Decode(pixel),request);
            if (expected && ps.varyings[0] == (1u << channel) &&
                ps.source.contains("attr0 [[user(locn" + std::to_string(route & 31) + "), flat]]") &&
                ps.source.contains(std::string("in.attr0.") + "xyzw"[channel])) return;
        } catch (const std::runtime_error& e) {
            if (!expected && std::string_view(e.what()).starts_with("unmatched_varying:")) return;
            throw;
        }
        throw std::runtime_error("incorrect linked parameter coverage");
    };
    for (Word channel = 0; channel < 4; ++channel) {
        consume(xy,1025,channel,channel < 2);
        consume(xyz,1026,channel,channel < 3);
        consume(rgba,1025,channel,true);
    }
    consume(xyz,1024,3,true);  // W exists only at PARAM0
    consume(xyz,1025,2,false); // unwritten location
    consume(xyz,2,2,false);    // conflicting interpolation
    consume(xyz,~0u,2,false);  // missing route
    PixelRequest duplicate;
    duplicate.formats = 9;
    duplicate.linked = true;
    duplicate.attributes = 2;
    duplicate.routes[0] = duplicate.routes[1] = 1026;
    duplicate.vertex_masks = xyz.varyings;
    Code pair{0xbefc0300,0xc8020202,0xc8060402,0xf800180f,0x01000100,0xbf810000};
    try {
        (void)pixel_msl(decoder.Decode(pair),duplicate);
        throw std::runtime_error("accepted duplicate PARAM2 route");
    } catch (const std::runtime_error& e) {
        if (!std::string_view(e.what()).contains("duplicate pixel interpolation route")) throw;
    }
    duplicate.routes[1] = 1024;
    (void)pixel_msl(decoder.Decode(pair),duplicate);
    consume(xy,1024,0,false); // unwritten location
    consume(xy,1,0,false);    // conflicting interpolation
    consume(xy,~0u,0,false);  // missing route
    reject(code,24,0x80);     // undefined X
    reject(code,24,0x8000);   // undefined Y
    reject(code,23,0x800);    // last PARAM
    reject(code,21,0x800);    // POS0 missing last
    reject(code,23,0x400);    // compressed
    reject(code,23,0x1000);   // valid mask
    reject(code,23,3);        // empty
    reject(full,23,10);       // unsupported XZ even with defined sources
    reject(code,23,0x210);    // color target
    auto early = code;
    std::swap_ranges(early.begin()+21,early.begin()+23,early.begin()+23);
    reject(early,21,0);       // PARAM before POS0
    code.insert(code.end()-1, {full[23],full[24]});
    reject(code,25,0);        // repeated location
}

void vertex_descriptor_pressure() {
    using namespace archive_graphics;
    using namespace ps5::gpu;
    constexpr Word raw = 0xf4080004u | (40u << 6), wait = 0xbf8cc07f;
    constexpr Word child = 0xf4280014u | (28u << 6);
    auto make = [&](unsigned count, Word last) {
        auto code = fixture(16,7);
        Code body;
        for (unsigned n = 0; n < count; ++n)
            body.insert(body.end(),{raw,0xfa000000u | (32*n),wait});
        body.insert(body.end(),{raw,0xfa000000u | last,wait,child,0xfa000260,wait,
                                0x7e0a021e}); // v5 = s30
        code.insert(code.begin()+14,body.begin(),body.end());
        return code;
    };
    auto lower = [](const Code& words) {
        return vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(words));
    };
    // Only the last descriptor is adjacent. Preserve the exact layout
    // below the slot limit and retry the same immediate child at capacity.
    constexpr Word last = 29*32+16;
    const auto ordinary = lower(make(29,27*32+16));
    if (ordinary.reads.back().parent_word || ordinary.reads[29].bytes != 16)
        throw std::runtime_error("unnecessary descriptor pairing");
    const auto code = make(30,last);
    const auto stage = lower(code);
    const auto& r = stage.reads.back();
    if (stage.reads.size() != 32 || stage.reads[29].slot != stage.reads[30].slot ||
        r.parent != 30 || r.parent_word != 4 || r.bytes != 16 || r.offset != 608 ||
        !stage.source.contains("r0 = b30[2];") || stage.source.contains("[[buffer(31)]]"))
        throw std::runtime_error("wrong descriptor or payload slot");
    std::array<Word,2> users{0x1000,0};
    std::array<Word,last/4+4> table{};
    const std::array<Word,4> descriptor_words{0x2000,16u<<16,39,0x4dfac};
    std::ranges::copy(descriptor_words,table.end()-4);
    std::array<uint8_t,16> payload{};
    const auto bytes = std::span{reinterpret_cast<const uint8_t*>(table.data()),sizeof(table)};
    Snapshot memory[]{{0x1000,bytes},{0x2260,payload}};
    auto bind_now = [&]{ return archive_graphics::bind(stage.reads,users,memory); };
    const auto bound = bind_now();
    if (bound.size() != 31 || bound.back().data.data() != payload.data() ||
        descriptor<4>({30,4},stage.reads,bound,users) != descriptor_words)
        throw std::runtime_error("lost upper descriptor words");
    auto bad_range = [&](std::string_view why) {
        try { (void)bind_now(); }
        catch (const Error& e) { if (e.reason == why) return; throw; }
        throw std::runtime_error("accepted invalid paired binding");
    };
    memory[1].data = std::span(payload).first(15);
    bad_range("missing_range");
    memory[1].data = payload;
    memory[0].data = bytes.first(bytes.size()-1);
    bad_range("missing_range");
    const Snapshot split[]{{0x1000,bytes.first(last)}, {0x1000+last,bytes.last(16)}, memory[1]};
    try {
        archive_graphics::bind(stage.reads,users,split);
        throw std::runtime_error("joined separate descriptor snapshots");
    } catch (const Error& e) {
        if (std::string_view(e.reason) != "missing_range") throw;
    }
    memory[0].data = bytes;
    table[table.size()-2] = 38;
    bad_range("buffer_bounds");
    table[table.size()-2] = 39;
    table[table.size()-4] = 0xffffff00u;
    table[table.size()-3] |= 0xffffu;
    bad_range("buffer_overflow");
    constexpr unsigned issue = 14+31*3;
    auto direct = code;
    direct.insert(direct.begin()+issue,0x7e0a022a); // read s42 directly before the child
    if (!translate(direct).contains("r0 = b29[6];"))
        throw std::runtime_error("upper table word mapped to the lower descriptor");
    auto conditional = code;
    conditional.insert(conditional.begin()+issue,{0xbf068080,0xbf840002});
    reject(conditional,issue+2,0); // a conditional child cannot authorize a retry
    reject(code,issue-1,0x100); // pending upper descriptor
    reject(code,issue+2,0x100); // pending payload
    reject(code,issue+1,1); // misaligned
    reject(make(30,last+16),issue,0); // gap cannot be covered
    reject(code,issue-3,1); // different root pair
    auto stale = code;
    stale.insert(stale.begin()+issue,0xbea90380); // overwrite s41
    reject(stale,issue+1,0);
}

void vcc_field_reads() {
    using namespace archive_graphics;
    using namespace ps5::gpu;
    constexpr Word wait = 0xbf8cc07f;
    // Compare a direct word in VCC_LO. Both arms write v5, using different
    // scalar destinations. Only the chosen arm has snapshots.
    Code body{
        0xf4201a84,0xfa000000,wait,0x7c1ad4f9,0x86860080,0xbf860008,
        0xf42c0604,0xfa000080,0xf4201a84,0xfa0000ac,wait,
        0x7e0a021f,0x7e08026a,0xbf820007,
        0xf4300a04,0xfa000020,0xf4280504,0xfa000060,wait,
        0x7e0a0237,0x7e080217};
    auto code = fixture(16,7);
    constexpr unsigned start = 14;
    code.insert(code.begin()+start,body.begin(),body.end());
    const auto stage = vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
    if (stage.reads.size() != 6 || !stage.source.contains("r0 = b1[7];") ||
        !stage.source.contains("r1 = b2[0];") || !stage.source.contains("r2 = b3[7];") ||
        !stage.source.contains("r3 = b4[3];") ||
        !stage.source.contains("(!(rdna_compare(0u, b0[0], 13u))) ? r2 : r0;"))
        throw std::runtime_error("incorrect uniform field selection");

    std::array<Word,4> users{0x2000,16u<<16,11,0x4dfac};
    Word bits{};
    std::array<uint8_t,64> wide{};
    std::array<uint8_t,16> small{};
    Snapshot memory[]{{0x2000,{reinterpret_cast<const uint8_t*>(&bits),4}},
                      {0,wide},{0,small}};
    auto bind_now = [&] { return archive_graphics::bind(stage.reads,users,memory); };
    auto missing = [&] {
        try { (void)bind_now(); }
        catch (const Error&) { return; }
        throw std::runtime_error("missing active scalar range accepted");
    };
    for (Word value : {0u,0x80000000u,1u,0xbf800000u,0x7fc00000u}) {
        bits = value;
        const bool fall = std::bit_cast<float>(bits) != 0.0f;
        users[2] = fall ? 11 : 7; // skipped x8 and DWORD outside the descriptor
        memory[1] = {fall ? 0x2080u : 0x2020u,std::span{wide}.first(fall ? 32 : 64)};
        memory[2] = {fall ? 0x20acu : 0x2060u,std::span{small}.first(fall ? 4 : 16)};
        const auto bound = bind_now();
        if (bound.size() != 5 || bound[1].data.data() != wide.data() ||
            bound[2].data.data() != (fall ? small.data() : wide.data()) ||
            bound[3].data.data() != wide.data()+(fall ? 0 : 32) ||
            bound[4].data.data() != (fall ? wide.data() : small.data()))
            throw std::runtime_error("skipped field address used");
        // Compare actual bindings with a wave vote over full and partial EXEC.
        for (unsigned width : {32u,64u}) {
            const uint64_t full = UINT64_MAX >> (64-width);
            for (uint64_t exec : {full,full & uint64_t{0x5555555555555555},uint64_t{1} << (width-1)}) {
                uint64_t vcc = 0;
                for (unsigned lane = 0; lane < width; ++lane)
                    if ((exec >> lane & 1) && std::bit_cast<float>(value) != 0.0f)
                        vcc |= uint64_t{1} << lane;
                if (bound[3].data.data() != wide.data()+(vcc ? 0 : 32))
                    throw std::runtime_error("wrong VCCZ vote");
            }
        }
        for (auto& snapshot : memory) {
            const auto data = snapshot.data;
            snapshot.data = data.first(data.size()-1);
            missing();
            snapshot.data = data;
        }
        --users[2];
        missing();
    }
    reject(code,start+2,0x100); // pending comparison
    reject(code,start+5,1); // wrong alternate
    reject(code,start+13,1); // jump into alternate
    reject(code,start+6,16u<<6); // descriptor overlap
    reject(code,start+16,(20u^40u)<<6); // overlap x16
    reject(code,start+8,2); // different descriptor
    reject(code,start+7,1); // misaligned
    for (auto index : {10u,18u}) reject(code,start+index,0x100);
    auto inject = [&](unsigned index, Word op) {
        auto changed = code;
        changed.insert(changed.begin()+start+index,op);
        reject(changed,0,0);
    };
    inject(5,0xbeeb0380); // stale VCC_HI
    inject(5,0xbeea0380); // stale VCC_LO
    inject(5,0xbe880380); // descriptor changed after comparison
    auto pending = code;
    pending.insert(pending.begin()+start+5,{0xf4200604,0xfa000004});
    reject(pending,0,0); // pending s24 before the split
    inject(5,0x7d840a80); // varying VCC = (id == 0), mixed at both widths
    inject(5,0x7d8a0b05); // empty VCC = (id != id), no reaching scalar test
    for (Word src : {31u,55u,23u,106u}) inject(body.size(),0x7e0a0200u | src);
    reject(code,start+20,23u^31u); // alternate reads the skipped x8
}

void vcc_paired_reads() {
    using namespace archive_graphics;
    using namespace ps5::gpu;
    constexpr Word wait = 0xbf8cc07f, raw = 0xf4080004;
    // s48:49 = 0 != s44. Both the source and the pair are recycled
    // after the copy to VCC. Only the selected x8 record is available.
    Code body{raw | (40u << 6),0xfa000000,wait,0xf4200014u | (44u << 6),0xfa000010,wait,
              0x7c1a58f9,0x8686b080,0xbeea0430,0xbeb00380,0xbeac0380,0xbf86000f};
    auto arm = [&](Word d, Word offset, Word source) {
        const Word base = d/2;
        body.insert(body.end(),{0x7e0c02f2,raw | (d << 6),0xfa000020,
            raw | ((d+4) << 6),0xfa000030,wait,
            0xf4280000u | ((d+8) << 6) | base,0xfa000000,
            0xf4241a80u | base,0xfa000040,0xf42c0000u | base,0xfa000000u | offset,wait,
            0x7e0a0200u | source});
    };
    arm(12,160,0);
    body.push_back(0xbf82000e);
    arm(24,96,7);
    auto code = fixture(16,7);
    code.insert(code.begin()+14,body.begin(),body.end());
    const auto stage = vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
    if (stage.reads.size() != 12 || !stage.source.contains("r1 = b6[0];") ||
        !stage.source.contains("r3 = b9[7];") ||
        !stage.source.contains("(!(rdna_compare(0u, b1[0], 13u))) ? r3 : r1;"))
        throw std::runtime_error("wrong VCCZ scalar join");

    std::array<Word,2> users{0x1000,0};
    std::array<Word,4> control{0x2000,16u<<16,2,0x4dfac}, data{0x3000,16u<<16,12,0x4dfac};
    std::array<Word,1> test{};
    std::array<uint8_t,16> common{};
    std::array<uint8_t,32> selected{};
    auto bytes = [](const auto& a) {
        return std::span{reinterpret_cast<const uint8_t*>(a.data()),sizeof(a)};
    };
    Snapshot memory[]{{0x1000,bytes(control)},{0x2010,bytes(test)},{0x1020,bytes(data)},
                      {0x1030,common},{0x3000,common},{0x3040,bytes(common).first(8)},{0x30a0,selected}};
    auto bind_now = [&]{ return archive_graphics::bind(stage.reads,users,memory); };
    auto bad = [&](std::string_view why) {
        try { (void)bind_now(); }
        catch (const Error& e) { if (e.reason == why) return; throw; }
        throw std::runtime_error("unproven paired scalar range");
    };
    for (Word bits : {0u,0x80000000u,1u,0xbf800000u,0x7fc00000u}) {
        test[0] = bits;
        memory[6].address = std::bit_cast<float>(bits) != 0.0f ? 0x30a0 : 0x3060;
        const auto bound = bind_now();
        for (unsigned slot : {6u,9u})
            if (bound.at(slot).data.data() != selected.data() || bound.at(slot).data.size() != 32)
                throw std::runtime_error("wrong VCCZ-selected payload");
        memory[6].address ^= 0xc0;
        bad("missing_range");
    }
    memory[6].address = 0x30a0;
    for (unsigned index : {2u,3u,4u,6u}) {
        const auto view = memory[index].data;
        memory[index].data = view.first(view.size()-1);
        bad("missing_range");
        memory[index].data = view;
    }
    {
        // Fallthrough overwrites its index, the alternate uses a distinct
        // destination. Both resolve the same table entry in this draw.
        auto indexed = code;
        indexed[54] = 0x7e0e0f06; // v7 = uint(v6)
        indexed.insert(indexed.begin()+55,{0xe0002000,0x80070507,0xbf8c3f70});
        indexed[40] += 3;
        indexed[39] = 0x7e0a0f06; // v5 = uint(v6)
        indexed.insert(indexed.begin()+40,{0xe0002000,0x80040505,0xbf8c3f70});
        indexed[25] += 3;
        const auto vs = vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(indexed));
        if (vs.buffers.size() != 1 || vs.buffers.front().descriptor != DescriptorRef{3,0})
            throw std::runtime_error("wrong paired indexed view");
        for (auto part : {"uint(as_type<float>(r0))", "uint(as_type<float>(r2))",
                          "(rdna_compare(0u, b1[0], 13u)) && r1 < shape0.y ? data0[r1 * shape0.x + 0u] : 0u",
                          "(!(rdna_compare(0u, b1[0], 13u))) && r3 < shape0.y ? data0[r3 * shape0.x + 0u] : 0u",
                          "(!(rdna_compare(0u, b1[0], 13u))) ? word232_0 : word160_0"})
            if (!vs.source.contains(part)) throw std::runtime_error(part);

        std::array<Word,4> desc{};
        std::array<uint8_t,32> storage{};
        std::vector<Snapshot> ranges(std::begin(memory),std::end(memory));
        ranges[3].data = bytes(desc);
        auto view = [&] {
            const auto bound = archive_graphics::bind(vs.reads,users,ranges);
            const auto& req = vs.buffers.front();
            return indexed_view(req,descriptor<4>(req.descriptor,vs.reads,bound,users),ranges);
        };
        auto invalid = [&](std::string_view why) {
            try { (void)view(); }
            catch (const Error& e) { if (e.reason == why) return; throw; }
            throw std::runtime_error("accepted bad paired indexed view");
        };
        auto gate = test;
        ranges[1].data = bytes(gate);
        for (bool take : {false,true}) {
            gate[0] = take ? 0 : 1;
            ranges[6].address = take ? 0x3060 : 0x30a0;
            desc = take ? std::array<Word,4>{0x5000,16u<<16,2,0x4dfac} :
                          std::array<Word,4>{0x4000,4u<<16,8,0x14204};
            invalid("missing_range");
            ranges.push_back({desc[0],storage});
            const auto live = view();
            if (live.address != desc[0] || live.stride != desc[1] >> 16 || live.records != desc[2] ||
                live.bytes.data() != storage.data()) throw std::runtime_error("stale paired view");
            ranges.back().data = bytes(storage).first(31);
            invalid("missing_range");
            ranges.back().data = storage;
            ranges.push_back({desc[0],storage});
            invalid("overlapping_snapshot");
            ranges.pop_back();
            desc[3] = 0;
            invalid("unsupported_buffer_control");
            desc[3] = 0x4dfac;
            desc[1] = 4u<<16;
            invalid("buffer_bounds");
            ranges.pop_back();
        }
        for (unsigned n : {40u,58u}) {
            reject(indexed,n,4); // immediate offset
            reject(indexed,n,0x1000); // OFFEN
            reject(indexed,n+1,1); // stale index
            reject(indexed,n+1,1u<<16); // different descriptor
            reject(indexed,n+1,1u<<24); // nonzero SOFFSET
            reject(indexed,n+2,1); // VM still pending
        }
        reject(indexed,49,0x100); // alternate table still pending
        reject(indexed,48,16); // different alternate table range
        auto skipped = indexed;
        skipped.erase(skipped.begin()+57,skipped.begin()+61);
        skipped[43] -= 4;
        reject(skipped,40,0); // no matching fetch on the other route
    }
    data[2] = 11;
    bad("buffer_bounds");
    users = {0xfffffff4u,0xffffu};
    bad("buffer_overflow");

    for (unsigned n : {16u,19u,31u,38u,46u,53u}) reject(code,n,0x100);
    reject(code,21,1); // nonzero immediate
    reject(code,22,2); // wrong pair
    for (Word write : {0xbeb00380u,0xbeb10380u}) {
        auto stale = code;
        stale.insert(stale.begin()+22,write);
        reject(stale,23,0); // compare pair clobbered before the VCC copy
    }
    reject(code,23,0xbeb00380u ^ 0xbeea0380u); // stale VCC
    reject(code,24,0xbeac0380u ^ 0xbe890380u); // stale table pointer
    reject(code,27,1); // different pointer
    reject(code,43,16); // different raw range
    reject(code,48,4); // different common child
    reject(code,51,2); // wrong descriptor
    reject(code,52,1); // misaligned offset
    reject(code,40,2); // join cuts the alternate
    auto inner = code;
    inner.insert(inner.begin()+40,{0xbeea247e,0xbf880001,0x7e0a0281,0xbefe046a});
    inner[25] += 4;
    (void)translate(inner);
    reject(inner,41,2); // nested skip escapes the arm
    reject(inner,43,2); // wrong EXEC restore
    for (Word reg : {0u,12u,24u,106u,107u}) {
        auto escaped = code;
        escaped.insert(escaped.begin()+55,0x7e0a0200u | reg);
        reject(escaped,55,0);
    }
}

void vcc_target_read() {
    using namespace archive_graphics;
    using namespace ps5::gpu;
    constexpr Word wait = 0xbf8cc07f, raw = 0xf4080004, buffer = 0xf4280000;
    auto code = fixture(16,7);
    code.insert(code.begin()+14,{
        raw | (40u << 6),0xfa000010,wait,              // s40:43 = descriptor via s8:9
        buffer | (44u << 6) | 20u,0xfa000020,wait,     // comparison record
        0x7c0900f9,0x8686b02c,0xbeea0430,             // s48:49 = s44 > 0, copy to VCC
        0xbf860002,0x7e0a02f2,0xbf820007,             // fallthrough sets v5 and skips both reads
        raw | (48u << 6),0xfa000010,wait,
        buffer | (52u << 6) | 24u,0xfa000010,wait,     // adjacent payload on VCCZ only
        0x7e0a0235});                                  // v5 = s53
    const auto stage = vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
    if (stage.reads.size() != 4 || stage.reads[0].slot != stage.reads[2].slot ||
        !stage.source.contains("!(rdna_compare(b1[0], 0u, 4u))") ||
        !stage.source.contains("r1 = b2[1];") || !stage.source.contains("? r1 : r0"))
        throw std::runtime_error("incorrect VCCZ target join");
    std::array<Word,2> users{0x1000,0};
    std::array<Word,4> descriptor{0x2000,16u<<16,3,0x4dfac}, test{}, payload{};
    auto bytes = [](const auto& a) {
        return std::span{reinterpret_cast<const uint8_t*>(a.data()),sizeof(a)};
    };
    Snapshot memory[]{{0x1010,bytes(descriptor)},{0x2020,bytes(test)},{0x2010,bytes(payload)}};
    auto missing = [&](std::span<const Snapshot> ranges) {
        try { archive_graphics::bind(stage.reads,users,ranges); }
        catch (const Error& e) { if (std::string_view(e.reason) == "missing_range") return; throw; }
        throw std::runtime_error("accepted missing VCCZ range");
    };
    for (Word bits : {1u,0u,0x80000000u,0x3f800000u,0xbf800000u,0x7f800000u,0x7fc00000u,~0u}) {
        test[0] = bits;
        const bool skip = std::bit_cast<float>(bits) > 0.0f;
        const auto limited = std::span(memory).first(2);
        if (!skip) missing(limited);
        const auto bound = archive_graphics::bind(stage.reads,users,skip ? limited : std::span(memory));
        if (bound.size() != 3 || bound.back().data.size() != 16 ||
            bound.back().data.data() != (skip ? bytes(test) : bytes(payload)).data())
            throw std::runtime_error("wrong VCCZ bytes after rebind");
    }
    // Compare the retired payload's Y into VCC, Z into s52:53 and W
    // into s54:55. W aliases the high word of the pair it defines.
    auto pairs = code;
    constexpr Word gt = 0x7c0900f9, choose = 0xd5010005;
    constexpr Word select_vcc = 261u | (264u << 9) | (106u << 18);
    pairs.erase(pairs.begin()+32);
    pairs.insert(pairs.begin()+32,{gt,0x86860035,gt,0x8686b436,gt,0x8686b637,
                                   0x87ea347e,choose,select_vcc,0x87ea367e,choose,select_vcc});
    pairs[25] = 0xbf820012;
    const auto compared = vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(pairs));
    for (auto part : {"bool mask152 = (true) && (rdna_compare(b2[2], 0u, 4u));",
                      "bool mask164 = (true) && (rdna_compare(b2[3], 0u, 4u));",
                      "(mask152) ? inst : id", "(mask164) ? inst : r1",
                      "(!(rdna_compare(b1[0], 0u, 4u))) ? r2 : r0"})
        if (!compared.source.contains(part)) throw std::runtime_error(part);
    test[0] = 0x3f800000u;
    const auto skipped = archive_graphics::bind(compared.reads,users,std::span(memory).first(2));
    if (skipped.size() != 3 || skipped.back().data.data() != bytes(test).data())
        throw std::runtime_error("private comparison bound skipped payload");
    test[0] = 0;
    for (Word bits : {0u,0x80000000u,1u,0x3f800000u,0xbf800000u,0x7f800000u,
                      0xff800000u,0x7fc00001u,0xff800001u}) {
        payload[2] = bits;
        payload[3] = bits ^ 0x80000000u;
        const auto live = archive_graphics::bind(compared.reads,users,memory);
        for (unsigned n : {2u,3u}) {
            Word x;
            std::memcpy(&x,live.back().data.data()+4*n,4);
            if (x != payload[n] || compare_scalar_f32(ScalarCompare::src_gt_zero,x) !=
                                   (std::bit_cast<float>(payload[n]) > 0.0f))
                throw std::runtime_error("incorrect ordered payload compare");
        }
    }
    reject(pairs,31,0x100); // payload still pending
    reject(pairs,34,1u << 9); // nonzero threshold
    reject(pairs,35,1); // wrong source component
    reject(pairs,35,1u << 23); // lane input
    reject(pairs,35,1u << 8); // unaligned pair
    reject(pairs,35,4u << 8); // outside the private payload
    for (unsigned bit = 16; bit < 32; ++bit) reject(pairs,37,1u << bit);
    auto reversed = pairs;
    std::swap_ranges(reversed.begin()+34,reversed.begin()+36,reversed.begin()+36);
    reject(reversed,36,0); // W comparison already killed Z
    for (Word src : {52u,54u}) {
        auto escaped = pairs;
        escaped.insert(escaped.begin()+44,0x87ea007eu | (src << 8));
        reject(escaped,44,0); // neither mask reaches the common suffix
    }

    // The outer fallthrough bypasses the payload. Otherwise Y, Z and W
    // select successive arms, with the original id surviving all three zeros.
    auto chain = pairs;
    chain.erase(chain.begin()+38,chain.begin()+44);
    chain.insert(chain.begin()+38,{
        0xbf860002,0x7e0a0282,0xbf820007,
        0x87ea347e,0xbf860002,0x7e0a0283,0xbf820003,
        0x87ea367e,0xbf860001,0x7e0a0284});
    chain[25] = 0xbf820016;
    const auto nested = vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(chain));
    for (auto part : {"bool mask164 = (true) && (rdna_compare(b2[2], 0u, 4u));",
                      "bool mask180 = (true) && (rdna_compare(b2[3], 0u, 4u));",
                      "r4 = (mask180) ? r3 : id;", "r5 = (!(mask164)) ? r4 : r2;",
                      "r6 = (!(rdna_compare(b2[1], 0u, 4u))) ? r5 : r1;",
                      "r7 = (!(rdna_compare(b1[0], 0u, 4u))) ? r6 : r0;", "7u & r7"})
        if (!nested.source.contains(part)) throw std::runtime_error(part);
    test[0] = 1;
    const auto bypass = archive_graphics::bind(nested.reads,users,std::span(memory).first(2));
    if (bypass.size() != 3 || bypass.back().data.data() != bytes(test).data())
        throw std::runtime_error("nested VCCZ required a skipped range");
    test[0] = 0;
    const auto active = archive_graphics::bind(nested.reads,users,memory);
    if (active.back().data.data() != bytes(payload).data())
        throw std::runtime_error("nested VCCZ lost active payload");

    reject(chain,31,0x100); // outstanding scalar read
    auto reject_edge = [&](unsigned index, Word change, unsigned where) {
        auto bad = chain;
        bad[index] ^= change;
        try { (void)translate(bad); }
        catch (const std::runtime_error& e) {
            if (std::string_view(e.what()).contains("at byte " + std::to_string(4*where) + " ")) return;
            throw;
        }
        throw std::runtime_error("accepted unproven nested VCCZ edge");
    };
    reject_edge(33,0x00800030,38); // defined lane id cannot drive a wave decision
    reject_edge(35,0xb400,41); // no predicate in the lower pair
    reject_edge(37,0xb600,45); // no predicate in the upper pair
    reject(chain,40,1); // divergent join
    for (unsigned n : {41u,45u}) {
        reject(chain,n,1u << 8); // odd source pair
        reject(chain,n,2u << 8); // other private pair
        reject(chain,n,1u << 16); // not VCC
        reject(chain,n,126u ^ 52u); // no EXEC
    }
    // No conditional SCC, VCC or private predicate may reach the suffix.
    for (Word consumer : {0x85068182u,0xbf860001u,0x87ea347eu,0x87ea367eu}) {
        auto escaped = chain;
        escaped.insert(escaped.begin()+48,{consumer,0x7e0a0281});
        reject(escaped,48,0);
    }

    memory[2].data = bytes(payload).first(15);
    missing(memory);
    test[0] = 1;
    memory[0].data = bytes(descriptor).first(15);
    missing(memory);

    for (unsigned n : {16u,19u,28u,31u}) reject(code,n,0x100); // incomplete LGKM wait
    reject(code,21,1); // comparison is not word zero
    reject(code,27,16); // different descriptor
    reject(code,29,2); // stale descriptor source
    reject(code,30,4); // unrelated payload
    reject(code,25,1); // payload escapes to common path
    for (auto [index,word] : {std::pair{22u,0xbeb10380u}, // stale predicate high
                              std::pair{23u,0xbeea0380u}, // stale VCC low
                              std::pair{23u,0xbe890380u}, // changed pointer high
                              std::pair{33u,0x7e0a0230u}, // descriptor past join
                              std::pair{33u,0x7e0a0235u}}) {
        auto stale = code;
        stale.insert(stale.begin()+index,word);
        reject(stale,index,0);
    }
}

void conditional_scalar_read() {
    using namespace archive_graphics;
    using namespace ps5::gpu;
    constexpr Word load = 0xf4200004u | (40u << 6), wait = 0xbf8cc07f;
    constexpr Word raw = 0xf4000006u | (40u << 6), consume = 0x7e0a0228;
    const Code body{
        load, 0xfa000008, wait,             // s40 = buffer(s8)[2]
        0x7c1a50f9, 0x86860080,             // VCC = 0 != s40
        0xbea80381, 0xbf870003,             // reuse s40 = 1, branch if VCCNZ
        raw, 0xfa000014, wait, consume      // s40 = *(s12:13 + 20), v5 = s40
    };
    std::array<Word,6> users{0x1000,16u<<16,1,0x4dfac,0x2000,0};
    std::array<Word,4> data{};
    const std::array<uint8_t,4> bytes{7,8,9,10};
    const Snapshot memory[]{
        {0x1000,{reinterpret_cast<const uint8_t*>(data.data()),sizeof(data)}},
        {0x2014,bytes}};
    const VertexState draw{0,users,memory};
    const VertexState limited{0,std::span(users).first(4),std::span(memory).first(1)};
    auto lower = [](const Code& arm, VertexState state) {
        auto words = fixture(16,7);
        words.insert(words.begin()+14,arm.begin(),arm.end());
        return vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(words),state);
    };
    auto reject_binding = [](std::string_view reason, auto run) {
        try { run(); }
        catch (const Error& e) { if (e.reason == reason) return; throw; }
        throw std::runtime_error("accepted invalid conditional binding");
    };
    for (Word bits : {0u,0x80000000u,1u,0x3f800000u,0x7fc00000u}) {
        const bool active = bits == 0 || bits == 0x80000000u;
        data[2] = bits;
        const auto state = active ? draw : limited;
        auto stage = lower(body,state);
        auto buffers = archive_graphics::bind(stage.reads,state.users,state.memory);
        if (stage.reads.size() != 1u+active || buffers.size() != stage.reads.size() ||
            stage.reads.front().expected_zero_f32 != active ||
            stage.source.contains("[[buffer(4)]]") != active ||
            !stage.source.contains(active ? "r0 = b4[0];" : "r0 = 1u;") ||
            (active && (buffers.back().slot != 4 || buffers.back().data.data() != bytes.data())))
            throw std::runtime_error("incorrect conditional scalar path");
        if (active) reject_binding("missing_range",[&]{
            archive_graphics::bind(stage.reads,users,limited.memory);
        });
        data[2] = active ? 1 : 0;
        reject_binding("stale_scalar_predicate",[&]{
            archive_graphics::bind(stage.reads,users,memory);
        });
    }
    auto reject_at = [&](Code arm, unsigned index, VertexState state) {
        try { (void)lower(arm,state); }
        catch (const std::runtime_error& e) {
            if (std::string_view(e.what()).contains("at byte " + std::to_string(4*(14+index)) + " ")) return;
            throw;
        }
        throw std::runtime_error("accepted unverified scalar path");
    };
    data[2] = 0;
    // A retired buffer source feeding s20:21 cannot specialize a VCC branch.
    auto explicit_pair = body;
    explicit_pair[4] |= 0x9400u;
    explicit_pair.insert(explicit_pair.begin(),0x7d840a83); // divergent VCC
    reject_at(explicit_pair,7,draw);
    reject_at(body,7,{});
    reject_at(body,7,{0,users}); // user words alone cannot authorize a read
    const Snapshot overlap[]{memory[0],memory[0]};
    reject_binding("overlapping_snapshot",[&]{ lower(body,{0,users,overlap}); });
    reject_binding("missing_range",[&]{ lower(body,{0,users,std::span(memory).last(1)}); });
    for (Word reg : {106u,107u}) {
        auto arm = body;
        arm[5] = 0xbe800381 | (reg << 16);
        reject_at(arm,6,draw);
    }
    auto arm = body;
    arm[2] |= 0x100;
    reject_at(arm,3,draw); // predicate still pending
    arm = body;
    arm[9] |= 0x100;
    reject_at(arm,10,draw); // raw consumer before retirement
    arm = body;
    std::rotate(arm.begin()+3,arm.begin()+5,arm.begin()+6);
    reject_at(arm,7,draw); // source replaced before comparison
    arm = body;
    arm[3] = 0x7d840a83; // varying id == 3
    arm[4] = 0xbf800000;
    reject_at(arm,6,draw);
    arm = body;
    arm.insert(arm.begin()+6,0xbe982414); // narrow EXEC using saved varying mask
    arm.insert(arm.begin(),{0x7d840a83,0xbe94046a}); // s20:21 = (id == 3)
    reject_at(arm,10,draw); // even intact uniform VCC cannot prove wave activity here
    data[2] = 1;
    // A skipped raw read with an unmapped pointer must leave only the
    // original predicate binding, even across a subsequent local VCC clear.
    auto skipped = body;
    skipped.insert(skipped.end(),{0xbf068080,0xbf840002,0xbeeb0380,0x7e0a026b});
    const VertexState unmapped{0,users,limited.memory};
    const auto stage = lower(skipped,unmapped);
    const auto bound = archive_graphics::bind(stage.reads,users,limited.memory);
    if (stage.reads.size() != 1 || !stage.reads[0].prefix() || stage.reads[0].sgpr != 0 ||
        stage.reads[0].offset != 8 || stage.reads[0].bytes != 4 || bound.size() != 1 ||
        bound[0].slot != 0 || bound[0].data.data() != memory[0].data.data())
        throw std::runtime_error("local VCC clear changed the predicate binding");
    data[2] = 0;
    reject_binding("stale_scalar_predicate",[&]{ archive_graphics::bind(stage.reads,users,limited.memory); });
    data[2] = 1;
    arm = body;
    arm.insert(arm.begin()+6,{load,0xfa000008});
    reject_at(arm,12,draw); // skipped wait cannot retire earlier work
    arm = body;
    arm[7] += 1u << 6;
    arm[10]++;
    reject_at(arm,10,draw); // skipped s41 definition
}

void indexed_descriptor_select() {
    using namespace archive_graphics;
    using namespace ps5::gpu;
    Code code = fixture(20,3);
    code.resize(14);
    code.insert(code.end(), {
        0xf40c0304u, 0xfa000000u, 0xbf8cc07fu, // s12:19 from s8:9
        0x9392ff10u, (8u << 16) | 5u, // byte offset s18 from s16
        0xbf068011u, // s17 == 0
        0xe0082000u, 0x80030805u, // independent XYZ into v8:10
        0x850fff0fu, 0x14204u, // s15 = SCC ? s15 : scalar control
        0xe0002004u, 0x12030c05u, // X into v12, index v5, s18 + 4
        0xbf8c3f70u, 0xf80008cfu, 0x0c0a0908u, 0xbf810000u
    });
    auto stage = vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
    const auto& xyz = stage.buffers.at(0);
    const auto& x = stage.buffers.at(1);
    if (stage.buffers.size() != 2 || xyz.formatted_words != 3 || x.formatted_words != 1 ||
        x.extent != 8 || !stage.source.contains("id < shape1.y ? data1[id * shape1.x + 1u] : 0u"))
        throw std::runtime_error("incorrect indexed X view after XYZ");

    std::array<Word,2> users{0x1000,0};
    std::array<Word,8> table{0x2000,24u << 16,2,0x4dfac,4u << 5};
    uint8_t data[48]{};
    data[32] = 71;
    const Snapshot memory[]{{0x1000,{reinterpret_cast<const uint8_t*>(table.data()),sizeof(table)}},
                            {0x2000,data}};
    auto view = [&](const IndexedBuffer& req) {
        auto bound = archive_graphics::bind(stage.reads,users,memory);
        auto desc = descriptor<4>(req.descriptor,stage.reads,bound,users);
        return indexed_view(req,desc,memory,stage.reads,bound,users);
    };
    auto invalid = [&](std::string_view reason) {
        try { (void)view(x); }
        catch (const Error& e) { if (e.reason == reason) return; throw; }
        throw std::runtime_error("accepted invalid indexed X view");
    };
    const auto first = view(x);
    if (first.address != 0x2004 || first.bytes[first.stride+4] != 71)
        throw std::runtime_error("wrong selected X offset");
    table[4] = 8u << 5;
    invalid("buffer_bounds"); // X fits, full float4 does not
    table[5] = 1;
    if (view(x).address != 0x2008 || view(xyz).address != 0x2000)
        throw std::runtime_error("descriptor select changed prior XYZ");
    table[4] = 1u << 5;
    invalid("buffer_bounds");
    table[4] = 0;
    table[5] = 0;
    table[3] ^= 1;
    invalid("unsupported_buffer_control");
    table[3] ^= 1;
    table[2] = 3;
    invalid("missing_range");

    reject(code,16,0x100); // scalar read pending
    reject(code,21,13u << 8); // X index still pending after XYZ
    reject(code,25,3u << 16); // absent descriptor at s0
    reject(code,25,22u << 24); // undefined s4 offset
    reject(code,26,1); // X still pending
    code.insert(code.begin()+22,0xbf800000u);
    reject(code,22,code[22] ^ 0x87138310u); // AND replaces SCC
}

void scheduled_descriptor() {
    using namespace archive_graphics;
    using namespace ps5::gpu;
    Code code = fixture(20,3);
    code.resize(14);
    code.insert(code.end(), {
        0xf4080004u | (12u << 6), 0xfa000000u, 0xbf8cc07fu, // s12:15
        0xbf06820eu, // s14 == 2
        // Only v10 changes, including an in-place MAC and shift-add.
        0x7e140305u, 0x06140a80u, 0x08140a80u, 0x36140a81u,
        0x20140a80u, 0x3e140b05u, 0x4a140a81u,
        0xd541000au, 244u | (261u << 9) | (243u << 18),
        0xd746000au, 266u | (131u << 9) | (193u << 18),
        0x850fff0fu, 0x4dfacu, // s15 = SCC ? original s15 : float4
        0xe00c2004u, 0x80030505u, // index v5 aliases X
        0xbf8c3f70u, 0xf80008cfu, 0x08070605u, 0xbf810000u
    });
    auto stage = vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
    const auto& request = stage.buffers.at(0);
    if (request.formatted_words != 4 || request.extent != 20)
        throw std::runtime_error("wrong scheduled descriptor extent");
    for (unsigned lane = 0; lane < 4; ++lane) {
        const auto word = "word124_" + std::to_string(lane);
        if (!stage.source.contains(word + " = id < shape0.y ? data0[id * shape0.x + " +
                                   std::to_string(lane+1) + "u] : 0u;"))
            throw std::runtime_error("lost original index or component");
    }
    std::array<Word,4> users{0x1000,0,0,0};
    std::array<Word,4> table{0x2000,20u << 16,2,0x14204};
    uint8_t data[40]{};
    const Snapshot memory[]{{0x1000,{reinterpret_cast<const uint8_t*>(table.data()),sizeof(table)}},
                            {0x2000,data}};
    // The loaded control and the literal are distinguishable even when
    // only one of them can legally supply four components.
    for (Word count : {2u,1u}) for (Word control : {0x14204u,0x4dfacu}) {
        table[2] = count;
        table[3] = control;
        auto bound = archive_graphics::bind(stage.reads,users,memory);
        auto desc = descriptor<4>(request.descriptor,stage.reads,bound,users);
        auto expected = table;
        if (count != 2) expected[3] = 0x4dfac;
        if (desc != expected) throw std::runtime_error("wrong selected descriptor");
        const bool valid = expected[3] == 0x4dfac;
        try {
            auto view = indexed_view(request,desc,memory);
            if (!valid || view.stride != 20 || view.bytes.size() != count*20)
                throw std::runtime_error("wrong selected view");
        } catch (const Error& e) {
            if (valid || std::string_view(e.reason) != "unsupported_buffer_control") throw;
        }
    }
    auto reject_descriptor = [](const Code& bad, unsigned pc) {
        try { (void)translate(bad); }
        catch (const std::runtime_error& e) {
            if (std::string_view(e.what()).starts_with("unsupported vertex scalar dataflow at byte " +
                                                       std::to_string(pc) + " ")) return;
            throw;
        }
        throw std::runtime_error("accepted unproven scheduled descriptor");
    };
    for (Word overwrite : {0xbe8e0381u,0x8712830cu}) { // replace comparison input or SCC
        auto changed = code;
        changed[18] = overwrite;
        reject_descriptor(changed,124);
    }
    reject(code,16,0x100); // descriptor pending
    reject(code,32,0x87000000u); // unknown scalar offset s7
    reject(code,33,1); // partial VM wait
    auto mixed = code;
    mixed.insert(mixed.begin()+18,{0xe00c2000u,0x80030c08u,0xbf8c3f70u});
    // Retiring a separate VM read does not prove the select.
    reject_descriptor(mixed,136);
}

void descriptor_lifetimes() {
    using namespace archive_graphics;
    using namespace ps5::gpu;
    for (unsigned lanes : {2u,3u,4u}) {
        auto code = fixture(20,3);
        code.resize(14);
        code.insert(code.end(),{
            0xf40c0304,0xfa000000,0xbf8cc07f, // descriptor, alternate, condition, offset
            0x7e0e0305,0x7e100305,            // old Z and W for short loads
        });
        if (lanes == 2) code.push_back(0xbe94047e); // save EXEC in s20:21
        if (lanes == 4) code.insert(code.end(),{
            0xbeea0310,                     // alternate in VCC low
            0xe00c2000,0x80031405,          // pending v20:23
        });
        code.push_back(0xbf068011); // s17 == 0
        const unsigned gap = code.size();
        if (lanes == 2) code.push_back(0xbeea0414); // move predicate to VCC
        if (lanes == 3) code.insert(code.end(),{0xf4080504,0xfa000000}); // s20:23
        if (lanes == 4) code.insert(code.end(),{
            0xbf8c3f71,0xd746000a,261u | (131u << 9) | (193u << 18)
        });
        code.push_back(lanes == 4 ? 0x850f6a0fu : 0x850f100fu);
        const unsigned read = code.size();
        code.insert(code.end(),{
            0xe0002004u | ((lanes-1) << 18),0x12030505, // index aliases X
            0xbf8c0070,0xf80008cf,0x08070605,0xbf810000
        });
        const auto stage = vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
        const auto& req = stage.buffers.back();
        if (req.formatted_words != lanes || req.extent != 4+4*lanes ||
            stage.reads.size() != (lanes == 3 ? 2u : 1u))
            throw std::runtime_error("unexpected scheduled read");
        std::array<Word,2> users{0x1000,0};
        std::array<Word,8> table{0x2000,24u << 16,2,0,0,0,4};
        uint8_t data[48]{};
        const Snapshot memory[]{{0x1000,{reinterpret_cast<const uint8_t*>(table.data()),sizeof(table)}},
                                {0x2000,data}};
        for (Word condition : {0u,1u}) {
            table[5] = condition;
            table[3] = condition ? 0x14204 : 0x4dfac;
            table[4] = condition ? 0x4dfac : 0x14204;
            auto bound = archive_graphics::bind(stage.reads,users,memory);
            auto desc = descriptor<4>(req.descriptor,stage.reads,bound,users);
            if (desc != std::array<Word,4>{0x2000,24u << 16,2,0x4dfac})
                throw std::runtime_error("lost descriptor source");
            auto view = indexed_view(req,desc,memory,stage.reads,bound,users);
            if (view.address != 0x2004 || view.stride != 24 || view.bytes.size() != 44)
                throw std::runtime_error("lost indexed byte offset");
        }
        reject(code,read+1,(18u ^ 7u) << 24); // unknown offset
        reject(code,read+2,1); // VM still outstanding
        if (lanes == 2) reject(code,gap+1,(16u ^ 106u) << 8); // VCC now holds a predicate
        if (lanes == 3) {
            for (unsigned dst : {12u,16u}) // pending descriptor or select operands
                reject(code,gap,(20u ^ dst) << 6);
            reject(code,read+1,(18u ^ 20u) << 24); // new load still pending
            // Isolate a replacement of the compared word. Neither select
            // arm nor the offset uses the pending destination.
            auto replaced = code;
            replaced.insert(replaced.begin()+gap-1,0xbe940311); // s20 = s17
            reject(replaced,gap,17u ^ 20u);
        }
        if (lanes == 4) {
            reject(code,gap,0x100); // mixed wait
            reject(code,gap+2,5u ^ 20u); // shift reads pending v20
        }
    }
}

void spill_descriptors() {
    using namespace archive_graphics;
    using namespace ps5::gpu;
    enum Schedule { reload, field, field_mac };
    for (auto schedule : {reload,field,field_mac}) {
        const bool extract = schedule != reload;
        auto code = fixture(20,3);
        code.resize(14);
        code.insert(code.end(), {
            0xf40c0304,0xfa000000,0xbf8cc07f, // s12:19 from s8:9
            0x93ebff10,0x80005,               // VCC high = byte offset from s16
        });
        if (extract) {
            code.insert(code.end(), {
                0xbe8403ff,0x01230fac,0xbe8503ff,0x0fac0456,
                0x93a8ff12,0x20005,            // s40 = bits 5:6 of s18
                0x98a8ff28,0xc0000,           // field = 12:16*index
                0x94e62804,                   // s102:103 = extract(s4:5, s40)
                0x886aff66,0x4d000,           // rebuild control from low half
                0x7e140267,                   // consume upper half too
                0xbf068011,                   // s17 == 0
            });
        } else {
            code.insert(code.end(), {
                0xbeea03ff,0x4dfac,
                0xd7610019,0x10212,0xd7610019,0x10413,0xd7610019,0x10610,
                0xbe920380,                   // reuse s18 after spilling it
                0xbf068011,
                0xd7600028,0x10319,0xd7600029,0x10519,
                0x7c0900f9,0x86869810,        // independent predicate s24:25
                0xd760002a,0x10719,
                0x7e32020e,                   // scratch is now free
                0xd569001a,0x20a28,           // restored s40 * id
            });
        }
        if (schedule == field_mac)
            code.insert(code.end(), {0xd51f0008,261u | (264u << 9) | (1u << 29)}); // inst += -id * inst
        const auto pick = unsigned(code.size());
        code.push_back(0x850f6a0f); // s15 = SCC ? s15 : VCC low
        if (schedule == field_mac) {
            // Overwrite the compared word, SCC and the replacement after selection.
            code.insert(code.end(), {0x9391ff10,0xc000e,0x93eaff10,0x1001a});
        }
        const auto load = unsigned(code.size());
        code.insert(code.end(), {
            0xe00c2004,0x6b030c05,0xbf8c3f70,
            0xf80008cf,0x0f0e0d0c,0xbf810000
        });
        auto stage = vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
        if (stage.buffers.size() != 1 || stage.buffers.front().formatted_words != 4 ||
            !stage.source.contains("id < shape0.y ? data0[id * shape0.x + 4u] : 0u") ||
            !stage.source.contains(extract ? ", true);" : "b0[6] * id;"))
            throw std::runtime_error("lost scalar source or formatted bounds");
        const auto& request = stage.buffers.front();
        std::array<Word,2> users{0x1000,0};
        std::array<Word,8> table{0x2000,28u << 16,2,0,8u << 5,1};
        uint8_t data[56]{};
        const Snapshot memory[]{{0x1000,{reinterpret_cast<const uint8_t*>(table.data()),sizeof(table)}},
                                {0x2000,data}};
        auto view = [&](Word control) {
            auto bound = archive_graphics::bind(stage.reads,users,memory);
            auto desc = descriptor<4>(request.descriptor,stage.reads,bound,users);
            if (desc != std::array<Word,4>{table[0],table[1],table[2],control})
                throw std::runtime_error("wrong selected descriptor");
            return indexed_view(request,desc,memory,stage.reads,bound,users);
        };
        auto invalid = [&](Word control) {
            try { (void)view(control); }
            catch (const Error&) { return; }
            throw std::runtime_error("accepted invalid spill descriptor");
        };
        for (Word index : {0u,1u,2u,3u}) {
            table[6] = index << 5;
            if (extract && (index == 1 || index == 2)) invalid(index == 1 ? 0x4d123 : 0x4d456);
            else if (view(0x4dfac).address != 0x2008) throw std::runtime_error("wrong offset");
        }
        table[5] = 0;
        invalid(0); // select the loaded control
        table[3] = 0x4dfac;
        if (schedule == field_mac) {
            table[6] = 1u << 5; // invalid replacement must be ignored on equality
            if (view(0x4dfac).address != 0x2008 || request.extent != 20)
                throw std::runtime_error("wrong selected range after MAC");
        }
        table[4] = 0;
        if (view(0x4dfac).address != 0x2000) throw std::runtime_error("stale offset");
        for (Word offset : {1u,12u}) {
            table[4] = offset << 5;
            invalid(0x4dfac);
        }
        table[4] = 0;
        table[2] = 3;
        invalid(0x4dfac); // snapshot has only two records
        auto reject_at = [&](Code bad, unsigned index, Word change, unsigned stop) {
            bad.at(index) ^= change;
            try { (void)translate(bad); }
            catch (const std::runtime_error& e) {
                if ((std::string(e.what()) + " ").contains("at byte " + std::to_string(4*stop) + " ")) return;
                throw;
            }
            throw std::runtime_error("accepted invalid descriptor schedule at " + std::to_string(index));
        };
        reject_at(code,16,0x100,17); // pending offset source
        reject_at(code,17,1u << 16,load); // VCC high undefined
        reject_at(code,load+1,2u << 16,load); // incomplete descriptor
        reject_at(code,load+2,1,load+3); // vector load outstanding
        if (schedule == field_mac) {
            reject_at(code,pick-1,1u << 18,pick-2); // unexpected SRC2
            reject_at(code,pick-1,1u << 29,pick-2); // missing negation
            reject_at(code,pick+2,14u ^ 31u,pick+1); // field crosses word
            auto clobber = code;
            clobber.insert(clobber.begin()+pick,0x87128310); // SCC overwritten
            reject_at(clobber,load+1,0,load+1);
        }
        if (extract) {
            reject_at(code,27,1u << 16,27); // odd destination
            reject_at(code,27,14u << 16,27); // s104:105
            reject_at(code,27,1,27); // odd source
            reject_at(code,27,4,27); // undefined s0:1
            reject_at(code,24,1u << 16,27); // three-bit index
            reject_at(code,26,16,27); // field can cross bit 63
            auto stale = code;
            stale.insert(stale.begin()+27,0xbea80380);
            reject_at(stale,27,0,28); // field overwritten
            for (Word reg : {4u,5u,40u,102u,103u}) {
                auto pending = code;
                pending.insert(pending.begin()+27,{0xf4000004u | (reg << 6),0xfa000000});
                pending.insert(pending.begin()+30,0xbf8cc07f);
                reject_at(pending,29,0,29);
            }
        } else {
            reject_at(code,pick-8,8u << 9,pick-9); // unsaved slot
            reject_at(code,pick-9,1,pick+1); // replace restored factor
            reject_at(code,pick-9,41u ^ 13u,pick+1); // replace descriptor stride
            reject_at(code,pick-9,41u ^ 17u,pick+1); // replace comparison input
            reject_at(code,pick-1,1,pick+1); // multiply uses another reload
            reject_at(code,pick-6,8u << 8,pick+1); // predicate overwrites s17
            reject_at(code,pick-3,code[pick-3] ^ 0x87128310u,pick+1); // SCC overwritten
            for (Word change : {4u,12u}) // no extension to XYZ or X
                reject_at(code,pick+1,change << 16,pick+1);
        }
    }
}

void formatted_relative() {
    using namespace archive_graphics;
    using namespace ps5::gpu;
    Code code = fixture(20,3);
    code.resize(14);
    code.insert(code.end(), {
        0x7e0e0308, // v7 = inst
        0xe0002004,0x80020c05,0xbf8c3f70, // v12 = format_x(s8:11, id, +4), wait
        0x341a1881,0x7e18050d, // v13 = v12 << 1, s12 = first active v13
        0xbefc030c,0x7e148705, // M0 = s12, v10 = v[5 + M0]
        0xf80008cf,0x0a0a0a0a,0xbf810000
    });
    std::array<Word,4> users{0x2000,8u << 16,3,0x14204};
    std::array<Word,6> data{7,1,8,0x80000001,9,1};
    const auto bytes = std::span(reinterpret_cast<const uint8_t*>(data.data()),sizeof(data));
    const Snapshot memory[]{{0x2000,bytes},{0x2004,bytes.first(4)}};
    VertexState draw{0,users,{memory,1},{},3};
    auto run = [&] {
        return vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),draw).source;
    };
    auto invalid = [&] {
        try { (void)run(); }
        catch (const Error&) { return; }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("accepted unproven formatted relative read");
    };
    if (!run().contains("uint r2 = r0;"))
        throw std::runtime_error("shifted index did not select v7");
    data[5] = 0;
    invalid(); // last invocation disagrees
    draw.vertex_count = 2;
    if (!run().contains("uint r2 = r0;")) throw std::runtime_error("wrong draw range");
    draw.vertex_count = 0;
    invalid();
    draw.vertex_count = 4;
    invalid();
    draw.vertex_count = 3;
    for (Word value : {0u,2u,126u,0xffffffffu}) {
        data[1] = data[3] = data[5] = value;
        if (!value) {
            if (!run().contains("uint r2 = id;")) throw std::runtime_error("wrong zero index");
        } else invalid(); // v9 undefined, then beyond v255
    }
    data[1] = data[3] = data[5] = 1;
    draw.memory = memory;
    invalid(); // partial snapshot alias
    const Snapshot short_view[]{{0x2000,bytes.first(23)}};
    draw.memory = short_view;
    invalid();
    draw.memory = {memory,1};
    draw.fixture = draw.memory;
    invalid();
    draw.fixture = {};
    users[1] = 4u << 16;
    invalid();
    users[1] = 8u << 16;
    draw.users = std::span(users).first(3);
    invalid();
    draw.users = users;
    auto insert = [&](unsigned at, Word word) {
        code.insert(code.begin()+at,word);
        invalid();
        code.erase(code.begin()+at);
    };
    insert(15,0x7e0a0308); // id overwritten
    insert(15,0xbe880380); // descriptor clobbered
    insert(18,0x7e180305); // stale load
    insert(19,0x7e1a0305); // stale shift
    insert(19,0xbf820001); // branch across first-lane read
    insert(20,0xbe8c0380); // stale scalar
    insert(21,0xbefc0380); // replaced M0
    code[17] = 0xbf8c3f71; // pending formatted read
    invalid();
    code[17] = 0xbf8c3f70;
    code[18] = 0x341a0a81; // shift id instead of load
    invalid();
    code[18] = 0x34181881; // in-place shift
    code[19] = 0x7e18050c;
    invalid();
    code[18] = 0x341a1881;
    code[19] = 0x7e12050d; // s9 aliases descriptor
    code[20] = 0xbefc0309;
    invalid();
}

void formatted_relative_loop() {
    using namespace archive_graphics;
    using namespace ps5::gpu;
    Code code = fixture(20,3);
    code.resize(14);
    code.insert(code.end(), {
        0x7d840a83, // varying VCC for partial-mask controls
        0xbe98047e,0xbe9a047e, // original EXEC and remaining lanes
        0x7e0c0308,0x7e0e0305, // v6 = inst, v7 = id
        0xe0002000,0x80020c05,0xbf8c3f70,
        0x341a1881, // v13 = v12 << 1
        0x7e1c050d,0x7da41a0e, // s14 = first active v13, EXEC &= s14 == v13
        0xbefc030e,0x7e208704,0x7e228705, // v16:17 = v[4:5 + M0]
        0x8a9a7e1a,0xbefe041a,0xbf85fff8,0xbefe0418, // remove, retry, restore
        0x850f8180, // observe SCC after the loop
        0xf80008cf,0x11101110,0xbf810000
    });
    std::array<Word,4> users{0x3000,4u << 16,3,0x14204};
    std::array<Word,3> data{1,0x80000001,1};
    const Snapshot memory[]{{0x3000,{reinterpret_cast<const uint8_t*>(data.data()),sizeof(data)}}};
    auto run = [&] {
        return vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),
                          {0,users,memory,{},3}).source;
    };
    const auto source = run();
    if (!source.contains("uint r3 = r0;") || !source.contains("uint r4 = r1;") ||
        !source.contains("(false) ? 0u : 1u"))
        throw std::runtime_error("wrong single-iteration relative pair or SCC");
    auto invalid = [&] {
        try { (void)run(); }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("accepted unproven relative loop");
    };
    auto reject = [&](unsigned at, Word replacement) {
        const auto original = code.at(at);
        code[at] = replacement;
        invalid();
        code[at] = original;
    };
    data.back() = 0;
    invalid(); // unequal indices would require a second iteration
    data.back() = 1;
    reject(15,0xbe98046a); // partial final restore
    reject(16,0xbe9a046a); // partial remaining mask
    reject(16,0xbe9a0418); // predicate copy instead of a fresh EXEC snapshot
    code.insert(code.begin()+19,0xbe9b0380); // stale high word of remaining lanes
    invalid();
    code.erase(code.begin()+19);
    reject(24,0x7da41a0f); // unrelated scalar
    reject(24,0x7da40a0e); // compare against id
    reject(25,0xbefc0382); // unrelated M0
    reject(26,0x7e0e8704); // first write clobbers second source
    reject(27,0x7e228707); // second source undefined
    reject(27,0x7e2287fe); // second source overflows
    reject(28,0x8a9a7e18); // wrong remaining pair
    reject(29,0xbefe0418); // re-enable original mask before retry
    reject(30,0xbf85fff9); // wrong loop header
    reject(30,0xbf84fff8); // reversed SCC sense
    reject(31,0xbefe041a); // restore exhausted mask
}

void selected_relative_loop() {
    using namespace archive_graphics;
    using namespace ps5::gpu;
    Code code = fixture(20,3);
    code.resize(14);
    code.insert(code.end(), {
        0xbe98047e,0xbe9a047e, // original and remaining EXEC
        0xf40c0304,0xfa000000,0xbf8cc07f, // s12:19 from s8:9
        0x93eaff10,0x0001001a,0xbf066a80, // bit 26 of s16 == 0
        0x7e0c0308,0x8594807e, // v6 = inst, s20:21 = SCC ? EXEC : 0
        0xd5010008,264u | (261u << 9) | (20u << 18), // v8 = mask ? id : inst
        0x7e0e0305, // v7 = id
        0x9391ff10,0x000c000e, // s17 = scalar byte offset
        0xbf068012,0x850f130f, // s15 = s18 == 0 ? s15 : s19
        0xe0002004,0x11030808,0xbf8c3f70, // overwrite address with load
        0x34141081, // v10 = v8 << 1
        0x7e1a050a,0x7da4140d, // s13 reuses descriptor after issue
        0xbefc030d,0x7e108704,0x7e128705,
        0x8a9a7e1a,0xbefe041a,0xbf85fff8,0xbefe0418,
        0xf80008cf,0x09080908,0xbf810000
    });
    std::array<Word,2> users{0x1000,0};
    std::array<Word,8> table{0x2000,12u << 16,3,0x14204,4u << 14,0,0,0};
    std::array<Word,9> data{0,0,1,0,1,0x80000001,1,0,1};
    auto bytes = [](const auto& a) {
        return std::span(reinterpret_cast<const uint8_t*>(a.data()),sizeof(a));
    };
    const Snapshot memory[]{{0x1000,bytes(table)},{0x2000,bytes(data)},{0x2008,bytes(data).first(4)}};
    VertexState draw{0,users,{memory,2},{},3};
    auto run = [&] {
        return vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),draw);
    };
    auto invalid = [&] {
        try { (void)run(); }
        catch (const Error&) { return; }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("accepted unproven selected relative loop");
    };
    const auto stage = run();
    if (stage.buffers.size() != 1 || stage.buffers[0].descriptor.computed.size() != 4 ||
        !stage.buffers[0].base_offset || !stage.source.contains(" ? id : inst;") ||
        !stage.source.contains(" * shape0.x + 1u]") ||
        !stage.source.contains(" = r1;") || !stage.source.contains(" = r3;"))
        throw std::runtime_error("wrong selected relative loop");
    data.back() = 0;
    invalid();
    draw.vertex_count = 2;
    (void)run();
    draw.vertex_count = 3;
    data.back() = 1;
    draw.memory = memory;
    invalid();
    draw.memory = {memory,2};
    auto reject = [&](Word& word, Word replacement) {
        const auto original = word;
        word = replacement;
        invalid();
        word = original;
    };
    reject(table[4],table[4] | (1u << 26)); // instance range unknown
    reject(table[4],0); // wrong record contents without scalar offset
    reject(table[4],2u << 14); // misaligned
    reject(table[4],8u << 14); // crosses stride with immediate
    reject(table[2],2); // last invocation out of bounds
    reject(table[6],1); // selects invalid alternate control
    reject(table[3],0x4dfac); // full format does not fit
    reject(code[18],0xbf800000); // pending scalar table
    reject(code[23],0x85947e80); // reversed EXEC choice
    reject(code[24],0xd5010108); // absolute source modifier
    reject(code[25],261u | (264u << 9) | (20u << 18)); // reversed index arms
    code.insert(code.begin()+26,0x7e100308); // address overwritten with inst
    invalid();
    code.erase(code.begin()+26);
    reject(code[33],0xbf8c3f71); // pending vector load
    // An earlier request with the same descriptor and a different offset
    // must not be used to specialize this read.
    code.insert(code.begin()+31,{0xe0002004,0x80030b05,0xbf8c3f70});
    (void)run();
    data.back() = 0;
    invalid();
}

void formatted_offsets() {
    using namespace archive_graphics;
    using namespace ps5::gpu;
    for (Word half : {106u,107u}) for (Word lanes : {3u,4u}) {
        Code code = fixture(20,3);
        code.resize(14);
        code.insert(code.end(), {
            0xf40c0004u | (12u << 6), 0xfa000000u, 0xbf8cc07fu, // s12:19 from s8:9
            0x9380ff10u | (half << 16), (8u << 16) | 5u, // offset from s16
            0xbf068011u, // s17 == 0
        });
        if (lanes == 3) code.push_back(0xbf800000u);
        else code.push_back(0x7e145505u); // reciprocal of v5
        code.insert(code.end(), {
            0x850fff0fu, 0x4dfacu, // s15 = SCC ? s15 : float4
            0xe0002004u | ((lanes-1) << 18), (half << 24) | 0x030c05u,
            0xbf8c3f70u, 0xf80008cfu, 0x0c0e0d0cu, 0xbf810000u
        });
        auto decode = [&] {
            return vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
        };
        auto stage = decode();
        if (stage.buffers.size() != 1 || stage.buffers[0].formatted_words != lanes ||
            !stage.source.contains("id < shape0.y ? data0[id * shape0.x + 1u] : 0u"))
            throw std::runtime_error("incorrect formatted index");
        const auto& request = stage.buffers.front();
        std::array<Word,2> users{0x1000,0};
        std::array<Word,8> table{0x2000,28u << 16,2,0x4dfac,0x2000 | (8u << 5),0};
        std::array<Word,14> data{};
        data[10] = 73; // second record + 8 scalar bytes + 4 immediate bytes
        auto bytes = [](const auto& a) {
            return std::span(reinterpret_cast<const uint8_t*>(a.data()),sizeof(a));
        };
        const Snapshot memory[]{{0x1000,bytes(table)},{0x2000,bytes(data)}};
        auto view = [&] {
            auto bound = archive_graphics::bind(stage.reads,users,memory);
            auto desc = descriptor<4>(request.descriptor,stage.reads,bound,users);
            return indexed_view(request,desc,memory,stage.reads,bound,users);
        };
        auto invalid = [&] {
            try { (void)view(); }
            catch (const Error&) { return; }
            throw std::runtime_error("accepted invalid formatted view");
        };
        auto result = view();
        if (result.address != 0x2008 || result.bytes[result.stride+4] != 73)
            throw std::runtime_error("wrong VCC byte offset");
        table[3] = 0;
        invalid();
        table[5] = 1;
        table[4] = 0;
        if (view().address != 0x2000) throw std::runtime_error("stale descriptor or offset");
        for (auto offset : {1u,12u}) {
            table[4] = offset << 5;
            invalid();
        }
        table[4] = 0;
        table[2] = ~0u;
        invalid();
        reject(code,16,0x100); // pending scalar data
        reject(code,17,(half ^ 18u) << 16); // missing offset
        reject(code,24,1); // outstanding vector load
        reject(code,23,1u << 16); // incomplete descriptor
        auto reject_vcc = [](const Code& bad) {
            try { (void)translate(bad); }
            catch (const std::runtime_error& e) {
                if (std::string_view(e.what()).starts_with("unproven formatted buffer VCC offset")) return;
                throw;
            }
            throw std::runtime_error("accepted unproven VCC offset");
        };
        auto clobbered = code;
        clobbered.insert(clobbered.begin()+23,0x7d840000u | (5u << 9) | 131u);
        reject_vcc(clobbered); // lane predicate replaced both words
        auto joined = code;
        joined.insert(joined.begin()+23,{0xbf840002u,0xbeea03ffu,4u});
        reject_vcc(joined); // conditional VCC write
        reject(code,20,code[20] ^ 0x87128310u); // intervening AND writes SCC

        // The same comparison survives an SDWA multiply and a conditional
        // move using an independent lane mask in s20:21.
        code.insert(code.begin()+20,{0x8594807eu,0xbf068011u,
            0x10140af9u,0x0686060cu,
            0xd501000au,264u | (261u << 9) | (20u << 18)});
        const auto scheduled = decode();
        if (scheduled.buffers.size() != 1 || scheduled.buffers[0].descriptor != request.descriptor ||
            scheduled.buffers[0].base_offset != request.base_offset)
            throw std::runtime_error("vector scheduling changed descriptor or offset");
    }
}
}

static void vertex_pc() {
    using namespace archive_graphics;
    auto code = fixture(9,7);
    // A literal V# follows the program. Read it through the relocated pair,
    // then fetch one DWORD using that descriptor after LGKMCNT(0).
    code.insert(code.begin()+14,{0xbe801f00,0x800000ff,256,0x82010180,
        0xf4080400,0xfa000000,0xbf8cc07f,0xf4200508,0xfa000000,0xbf8cc07f});
    const auto program = ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code);
    for (uint64_t entry : {0x200001000ull,0xffffff00ull}) {
        Code allocation(83);
        std::copy(code.begin(),code.end(),allocation.begin());
        const Word descriptor[]{0x4000,16<<16,1,0x4dfac};
        std::copy_n(descriptor,4,allocation.begin()+79);
        const uint8_t data[16]{42};
        const ps5::gpu::Snapshot memory[]{
            {entry,{reinterpret_cast<const uint8_t*>(allocation.data()),allocation.size()*4}},
            {0x4000,data}};
        const auto stage = vertex_msl(program,{entry,{},memory});
        const auto bound = archive_graphics::bind(stage.reads,{},memory);
        if (bound.size()!=2 || bound[1].data[0]!=42)
            throw std::runtime_error("wrong relocated vertex descriptor");
    }
}

static void vertex_typed_bytes() {
    using namespace archive_graphics;
    using namespace ps5::gpu;
    auto code = fixture(20,3);
    code.resize(14);
    // v2 = id << 3. Place the table at entry+256, crossing a low-word
    // carry. The second XY overwrites its own address register.
    code.insert(code.end(), {
        0x34040a83,0xbe8303ff,0x10005004,0xb0020048,
        0xbe801f00,0x800000ff,180,0x82010180,
        0xea011000,0x80000002,0xea011030,0x80000202,0xbf8c3f70,
        0xf80008cf,0x03020100,0xbf810000});
    constexpr uint64_t entry = 0xffffff00;
    Code allocation(64+18);
    std::copy(code.begin(),code.end(),allocation.begin());
    const Snapshot owner{entry,{reinterpret_cast<const uint8_t*>(allocation.data()),allocation.size()*4}};
    const std::span memory(&owner,1);
    auto lower = [&](const Code& input, VertexState state) {
        return vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(input),state);
    };
    const auto stage = lower(code,{entry,{},memory});
    auto check = [](bool ok) {
        if (!ok) throw std::runtime_error("incorrect vertex byte addressing");
    };
    check(stage.buffers.size() == 1 && stage.source.contains("r0 = id << (3u & 31u)") &&
          stage.source.contains("r0 <= shape0.y - 8u ? data0[(r0 >> 2u) + 0u]") &&
          stage.source.contains("data0[(r0 >> 2u) + 1u]") &&
          stage.source.contains("r0 <= shape0.y - 56u ? data0[(r0 >> 2u) + 12u]") &&
          stage.source.contains("data0[(r0 >> 2u) + 13u]"));
    const auto& request = stage.buffers.front();
    auto words = descriptor<4>(request.descriptor,{},{},{});
    auto resolve = [&](std::span<const Snapshot> snapshots, unsigned vertices = 3) {
        return indexed_view(request,words,snapshots,{},{},{},vertices);
    };
    const auto view = resolve(memory);
    check(view.address == entry+256 && view.bytes.data() == owner.data.data()+256 &&
          view.bytes.size() == 72 && view.records == 72 && !view.stride);
    auto invalid = [](auto action) {
        try { action(); }
        catch (const Error&) { return; }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("accepted unverified vertex byte read");
    };
    invalid([&]{ resolve({}); });
    invalid([&]{ resolve(memory,0); });
    invalid([&]{ resolve(memory,4); });
    invalid([&]{ resolve(memory,UINT32_MAX); });
    const Snapshot other[]{ {entry+256,view.bytes} };
    const Snapshot alias[]{owner,other[0]};
    const Snapshot short_owner[]{ {entry,owner.data.first(owner.data.size()-1)} };
    invalid([&]{ resolve(other); });
    invalid([&]{ resolve(short_owner); });
    const uint64_t top = (uint64_t{1} << 48)-256;
    const Snapshot high[]{ {top,owner.data} };
    invalid([&]{ lower(code,{top,{},high}); }); // PC addition exceeds 48 bits
    invalid([&]{ resolve(alias); });
    invalid([&]{ lower(code,{entry,{},short_owner}); });
    invalid([&]{ lower(code,{entry,{},{},memory}); });
    invalid([&]{ lower(code,{entry+256,{},memory}); });
    for (auto [n,mask] : std::initializer_list<std::pair<unsigned,Word>>{
            {0,4},{0,1},{1,1u<<16},{2,4},{3,1},{3,0x5000},{3,1u<<28}}) {
        words[n] ^= mask;
        invalid([&]{ resolve(memory); });
        words[n] ^= mask;
    }
    auto change = [&](unsigned n, Word replacement) {
        auto changed = code;
        changed[n] = replacement;
        std::copy(changed.begin(),changed.end(),allocation.begin());
        invalid([&]{ lower(changed,{entry,{},memory}); });
        std::copy(code.begin(),code.end(),allocation.begin());
    };
    change(14,0x34040a81); // shift by one
    change(16,0x10000004); // unbound resource
    change(16,0x10005005); // unverified control
    auto smaller = code;
    smaller[17] = 0xb0020044; // last X fits, last Y does not
    std::copy(smaller.begin(),smaller.end(),allocation.begin());
    const auto narrow = lower(smaller,{entry,{},memory});
    const auto& r = narrow.buffers.at(0);
    const auto desc = descriptor<4>(r.descriptor,{},{},{});
    invalid([&]{ indexed_view(r,desc,memory,{},{},{},3); });
    std::copy(code.begin(),code.end(),allocation.begin());
    change(17,0xb002004c); // resource past owner
    change(20,182); // misaligned PC displacement
    change(21,0xbe810380); // replace high half
    change(22,0xea091000); // different instruction format
    change(24,0xea011032); // misaligned immediate
    change(26,0xbf8c3f71); // Y still pending
}

// Generate a counter loop with independent register allocation. Its six
// reads are conditional. Only an all-zero bound can skip both views.
void counter_loop() {
    Code body{0xf4240106,0xfa000000,0xbf8cc07f, // s4:5, retired
              0x36640aff,255,                   // v50 = id & 255
              0xbf068080,0xbf840000};
    for (Word r = 64; r < 76; ++r) body.push_back(0x7e000280 | (r << 17));
    const auto seed = body.size();
    body.insert(body.end(),{0xbeeb0380,0xbe96047e,0x7d22646b,0xbf880000,
        0x4a420a6b,0x936a6b04,0x816b816b,0x4a40106a,0x4a444081});
    const auto first = body.size();
    auto issue = [&](Word base, Word reg, bool wide) {
        body.push_back(wide ? 0xe00c2000 : 0xe0002000);
        body.push_back(0x80000000 | ((base/4) << 16) | (reg << 8) | reg);
    };
    for (Word r : {32u,33u,34u}) issue(8,r,false);
    body.insert(body.end(),{0xbf8c3f71,0x7e420d21,0xbf8c3f70,
        0xd76f0020,0x120u << 18 | 136u << 9 | 0x122u,
        0x107842ff,0x3f000000,0xd7460020,0x120u << 18 | 129u << 9 | 0x120u,
        0x4a504081,0x4a584082});
    const auto second = body.size();
    for (Word r : {32u,40u,44u}) issue(24,r,true);
    Word dst = 64;
    for (Word r : {32u,33u,34u,40u,41u,42u,43u,44u,45u,46u,47u,35u}) {
        if (r == 32 || r == 40 || r == 44)
            body.push_back(r == 32 ? 0xbf8c3f72 : r == 40 ? 0xbf8c3f71 : 0xbf8c3f70);
        body.push_back(0x3e000100 | (dst++ << 17) | (60u << 9) | r);
    }
    const auto edge = body.size();
    body.push_back(0xbf820000 | ((seed+2-edge-1) & 0xffff));
    body[seed+3] |= body.size()-seed-4;
    body.push_back(0xbefe0416);
    body[6] |= body.size()-7;
    auto verify = [&](const Code& input, bool expected) {
        auto code = fixture(16,7);
        code.insert(code.begin()+14,input.begin(),input.end());
        try { (void)translate(code); }
        catch (const std::runtime_error& e) {
            if (std::string_view(e.what()).starts_with("guarded counter loop requires conditional buffer binding") == expected)
                return;
            throw;
        }
        throw std::runtime_error("bound a conditional loop view");
    };
    verify(body,true);
    // The exact draw variant obtains the packed count/base from v5 (id).
    // s4 controls both the outer branch and the two index calculations.
    using namespace archive_graphics;
    using namespace ps5::gpu;
    Code exact{body[0],body[1],body[2],0xbf088104,0xe0002000,0x80070a05,0xbf8c3f70,
               0x366414ff,255,0x2c661488,0xd569000a,0x26404,0x4a681533};
    const auto delta = exact.size()-6;
    exact.insert(exact.end(),body.begin()+6,body.end());
    exact[seed+delta+4] = 0x4a42686b;
    exact[seed+delta+7] = 0x4a40666a;
    auto request = [](const Code& ops) {
        auto program = fixture(16,7);
        program.insert(program.begin()+14,ops.begin(),ops.end());
        try { (void)translate(program); }
        catch (const VertexCounterRequest& result) { return result; }
        throw std::runtime_error("unexpected executable counter stage");
    };
    const auto plan = request(exact);
    auto reject_request = [&](Code altered) {
        try { (void)request(altered); }
        catch (const std::runtime_error& e) {
            if (std::string_view(e.what()).starts_with("guarded counter loop requires conditional buffer binding"))
                return;
            throw;
        }
        throw std::runtime_error("accepted a different counter producer");
    };
    for (auto [pos,mask] : {std::pair{3,0x100u}, // branch threshold
                            {5,5u ^ 8u},         // instance instead of vertex
                            {9,1u},              // shifted base
                            {11,1u}}) {          // other word of scalar pair
        auto changed = exact;
        changed[pos] ^= mask;
        reject_request(changed);
    }
    auto overwritten = exact;
    overwritten.insert(overwritten.begin()+seed+delta,0x7e680280); // replace v52
    overwritten[13]++;
    reject_request(overwritten);
    std::array<Word,24> users{};
    auto view = [&](unsigned slot, Word addr, Word size, Word count) {
        users[slot] = addr;
        users[slot+1] = size << 16;
        users[slot+2] = count;
        users[slot+3] = size == 4 ? 0x14204 : 0x4dfac;
    };
    view(4,0x1000,16,1);
    view(20,0x2000,4,3);
    view(0,0x4000,4,1024);
    view(16,0x8000,16,1536);
    Word scalar[4]{3}, packed[]{0,0x401,0x4ff}, table[1024]{}, records[1536*4]{};
    for (unsigned k = 0; k < 255; ++k) {
        table[4+3*k] = k;
        table[5+3*k] = 1;
        table[769+k] = 700+k;
    }
    for (unsigned n = 0; n < 1536*4; ++n) records[n] = n+900;
    auto bytes = [](const auto& data) {
        return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(data),sizeof(data));
    };
    const Snapshot memory[]{{0x1000,bytes(scalar)},{0x2000,bytes(packed)},
                             {0x4000,bytes(table)},{0x8000,bytes(records)}};
    VertexState draw{.users=users,.memory=memory,.vertex_count=3};
    for (unsigned id = 0; id < 3; ++id) {
        const unsigned count = id == 0 ? 0 : id == 1 ? 1 : 255;
        for (unsigned k = 0; k <= count; ++k) {
            const auto step = plan.step(draw,id,k);
            if (step.active != (k < count)) throw std::runtime_error("incorrect active lane");
            if (!step.active) continue;
            const unsigned base = 3*(256+k);
            if (step.indices != std::array<unsigned,6>{4+3*k,4+3*count+k,5+3*k,base,base+1,base+2} ||
                step.data[1][0] != table[4+3*count+k] || step.data[5][3] != records[4*base+11])
                throw std::runtime_error("incorrect counter fetch");
            plan.recheck(draw,step);
        }
    }
    const auto first_step = plan.step(draw,2,0);
    auto fails = [](std::string_view why, auto run) {
        try { run(); }
        catch (const Error& e) { if (why == e.reason) return; throw; }
        throw std::runtime_error("accepted invalid counter binding");
    };
    // Append a genuine second arm with its own allocation. Use SDWA
    // DWORD adds, reverse MAC operands and put the first W first in VM(0).
    const auto split = exact.size();
    auto both = [&](Code code) {
        const auto shift = code.size()-split;
        const auto branch = shift+13;
        const auto skip = code.size();
        code.push_back(0xbf820000);
        code[branch]++;
        code.insert(code.end(),exact.begin()+14,exact.begin()+seed+delta+4);
        const auto exit = code.size()-1;
        code.insert(code.end(),{0x4aa2d6f9,0x86060634,0x936a6b04,0x816b816b,
            0x4aa0d4f9,0x86060633,0xe0002000,0x80025050,0xe0002000,0x80025151,
            0xbf8c3f71,0xd7460050,0x150u << 18 | 129u << 9 | 0x150u,
            0xbf8c3f70,0x7ea20d51,0x4aa8a081,0x4ab0a082,0x10b8a2ff,0x3f000000});
        for (Word r : {80u,84u,88u})
            code.insert(code.end(),{0xe00c2000,0x80060000u | (r << 8) | r});
        for (Word j : {0u,1u,2u,3u,4u,5u,6u,11u,7u,8u,9u,10u}) {
            if (j == 0 || j == 3 || j == 11)
                code.push_back(j == 0 ? 0xbf8c3f72 : j == 3 ? 0xbf8c3f71 : 0xbf8c3f70);
            const auto source = j == 11 ? 83 : 80+j+(j >= 3);
            code.push_back(0x3e00015c | ((64+j) << 17) | (source << 9));
        }
        code.push_back(0xbf820000 | ((exit-2-code.size()) & 65535));
        code[exit] = 0xbf880000 | (code.size()-exit-1);
        code.push_back(0xbefe0416);
        code[skip] |= code.size()-skip-1;
        return code;
    };
    {
        auto identified = draw;
        identified.base = 0x20000;
        const auto split_plan = request(both(exact));
        const auto prior = split_plan.validate_join(identified);
        fails("missing_counter_program",[&]{ split_plan.evaluate_join(identified,prior,0,32,0); });
        fails("missing_counter_program",[&]{ plan.evaluate_wave(identified,plan.validate(identified),0,64,0); });
    }
    try {
        using Link = VertexCounterLink;
        auto code = fixture(16,7);
        const auto body = both(exact);
        code.insert(code.begin()+14,body.begin(),body.end());
        if (code.size() > 200) throw std::runtime_error("counter fixture too large");
        code.resize(200,0xbf800000);
        // tests/gpu/primitive.cpp profiled registration, with the two
        // primitive controls and an unrelated pixel slot.
        constexpr Word flags = 0x802c0017, control = 24u << 1;
        Code h(376/4);
        h[0] = 0x34333231;
        h[1] = 0x18;
        h[2] = 0x30000+96;
        h[4] = 0x20000;
        h[8] = 0x30000+152;
        h[16] = 376;
        h[17] = 800;
        h[22] = 2u << 16;
        h[23] = 5;
        Code sh{0xc8,0x200,0xc9,0,0x8a,flags,0x8b,control,0xa,0x1000};
        std::copy(sh.begin(),sh.end(),h.begin()+38);
        SubmissionCapture capture{Origin::generated,1,1,0x400,
            {0x10000,{0xc0039f00,0x50000,0,0x80000000,1,
                      0xc0036400,0x51000,0,0x80000000,2,
                      0xc0036300,0x52000,0,0x80000000,5,
                      0xc0187600,0x8c}},{},{},{}};
        auto& commands = capture.commands.words;
        commands.insert(commands.end(),users.begin(),users.end());
        const auto packet = commands.size();
        // A later SH overwrite must not affect this draw.
        commands.insert(commands.end(),{0xc0012d00,3,2,0xc0017600,0x8a,flags^0x1000});
        auto add = [&](Word address, const Code& words) {
            auto& r = capture.resources.emplace_back();
            r.address = address;
            r.bytes.resize(4*words.size());
            std::memcpy(r.bytes.data(),words.data(),r.bytes.size());
        };
        add(0x30000,h);
        add(0x20000,code);
        add(0x50000,{0x2d5,0x02402000});
        add(0x51000,{0x242,4,0x24a,0});
        add(0x52000,sh);
        add(0x1000,{3,0,0,0});
        add(0x2000,{0,0x401,0});
        Code data(1024);
        data[4] = data[5] = 1;
        data[7] = 3;
        add(0x4000,data);
        add(0x8000,Code(1536*4,std::bit_cast<Word>(2.f)));
        auto put = [](auto& c, unsigned slot, unsigned index, Word value) {
            auto& bytes = c.resources.at(slot).bytes;
            if (index >= bytes.size()/4) throw std::runtime_error("counter fixture offset");
            std::memcpy(bytes.data()+4*index,&value,4);
        };
        auto mode = [&](auto& c, Word value) {
            put(c,0,43,value);
            put(c,4,5,value);
        };
        for (Word stride : {0u,1u,3u}) {
            put(capture,5,0,stride);
            const auto link = Link::bind(capture,packet);
            const auto wave = link.evaluate(capture);
            if (link.mode() != Link::Mode{0xc0,true,false,true} || wave.counter != 1 ||
                wave.exec != 7 || wave.lanes[1].vgpr[64] != std::bit_cast<Word>(stride > 1 ? 3.f : 1.f) ||
                wave.lanes[1].written[80] != (stride <= 1))
                throw std::runtime_error("wrong registered counter evaluation");
            auto altered = capture;
            put(altered,6,2,0x400);
            fails("stale_counter_draw",[&]{ link.evaluate(altered); });
            for (unsigned bit : {18u,21u,23u,31u}) {
                altered = capture;
                mode(altered,flags^(1u << bit));
                fails("stale_counter_program",[&]{ link.evaluate(altered); });
            }
        }
        auto multi = [&](Word width, Word stride, Word vertices) {
            auto c = capture;
            put(c,2,1,width == 32 ? 0x02402000 : 0x02002000);
            put(c,5,0,stride);
            c.commands.words[packet+1] = vertices;
            c.commands.words[17+22] = vertices; // packed descriptor records
            c.resources[6].bytes.resize(4*vertices);
            for (unsigned i = 0; i < vertices; ++i) put(c,6,i,i%2 ? 0x401 : 0);
            // Only the final lane uses record 2. Two weights (3 and 5)
            // times 0.5 and a vector of twos give eight per component.
            put(c,6,vertices-1,0x1002);
            put(c,7,16,2);
            put(c,7,16+stride,2);
            put(c,7,16+2*stride,3);
            put(c,7,17+2*stride,5);
            return c;
        };
        for (Word width : {32u,64u}) for (Word stride : {1u,3u}) {
            for (Word vertices : {width-1,width,width+1,2*width,2*width+3}) {
                const auto c = multi(width,stride,vertices);
                const auto bound = Link::bind(c,packet);
                const auto result = bound.evaluate_all(c);
                const unsigned lanes = (vertices-1)%width+1;
                const auto& last = result.last;
                if (result.waves != (vertices+width-1)/width || last.exec != (UINT64_MAX >> (64-lanes)) ||
                    last.counter != 2 || last.vcc_lo != stride || last.lanes[lanes-1].count != 2)
                    throw std::runtime_error("incorrect linked wave coverage");
                for (unsigned n = 0; n < lanes; ++n) {
                    const float expected = n+1 == lanes ? 8.f : n%2 ? (stride == 1 ? 1.f : 3.f) : 0.f;
                    for (unsigned j = 64; j < 76; ++j)
                        if (last.lanes[n].vgpr[j] != std::bit_cast<Word>(expected))
                            throw std::runtime_error("wrong final linked accumulator");
                }
            }
            auto c = multi(width,stride,2*width+1);
            const auto bound = Link::bind(c,packet);
            auto stale = c;
            mode(stale,flags^(1u<<21));
            fails("stale_counter_program",[&]{ bound.evaluate_all(stale); });
            stale = c;
            put(stale,7,17+2*stride,6);
            fails("stale_counter_draw",[&]{ bound.evaluate_all(stale); });

            // A finite operand overflows on multiplication only in the
            // one-lane tail, then only in the middle wave on a fresh bind.
            put(c,8,2*12,0x7f7fffff);
            for (unsigned bad_id : {2*width,width}) {
                put(c,6,2*width,0);
                put(c,6,bad_id,0x1002);
                const auto bad = Link::bind(c,packet);
                const auto first_wave = bad.evaluate(c);
                if (first_wave.counter != 1 || first_wave.exec != (UINT64_MAX >> (64-width)))
                    throw std::runtime_error("wrong first wave before late failure");
                for (unsigned n = 0; n < width; ++n) {
                    const float expected = n%2 ? (stride == 1 ? 1.f : 3.f) : 0.f;
                    for (unsigned j = 64; j < 76; ++j)
                        if (first_wave.lanes[n].vgpr[j] != std::bit_cast<Word>(expected))
                            throw std::runtime_error("incorrect first wave before late failure");
                }
                try { bad.evaluate_all(c); }
                catch (const Error& e) {
                    if (std::string_view(e.reason) == "invalid_counter_float" && e.offset == bad_id) continue;
                    throw;
                }
                throw std::runtime_error("missed late linked overflow");
            }
            for (unsigned i = 0; i <= 2*width; ++i) put(c,6,i,0);
            c.resources.resize(7);
            const auto zero = Link::bind(c,packet).evaluate_all(c);
            if (zero.waves != 3 || zero.last.exec != 1 || zero.last.counter || zero.last.vcc_lo)
                throw std::runtime_error("wrong zero-trip linked waves");
        }
        auto oversized = multi(32,3,1100);
        for (unsigned i = 0; i < 1100; ++i) put(oversized,6,i,0x4ff);
        fails("counter_evidence_limit",[&]{ Link::bind(oversized,packet); });
        auto instanced = capture;
        instanced.commands.words.insert(instanced.commands.words.begin()+packet,{0xc0002f00,2});
        fails("unsupported_draw",[&]{ Link::bind(instanced,packet+2); });
        auto indexed = capture;
        indexed.commands.words.resize(packet);
        indexed.commands.words.insert(indexed.commands.words.end(),
            {0xc0017a00,0x20000243,0x400,0xc0042700,3,0x60000,0,3,0});
        fails("unsupported_draw",[&]{ Link::bind(indexed,packet+3); });
        auto predicated = capture;
        predicated.commands.words[packet] |= 1;
        predicated.commands.words.insert(predicated.commands.words.begin()+packet,{0xc0022000,0x31100,0x60000,0});
        fails("unsupported_draw",[&]{ Link::bind(predicated,packet+4); });
        auto no_vertices = capture;
        no_vertices.commands.words[packet+1] = 0;
        fails("unsupported_draw",[&]{ Link::bind(no_vertices,packet); });
        // Generated extent controls only. Keep an interior entry in the
        // larger allocation and vary the header size independently.
        for (Word extent : {1408u,3264u}) {
            auto larger = capture;
            auto& bytes = larger.resources[1].bytes;
            if (extent == 3264) {
                bytes.insert(bytes.begin(),256,0);
                put(larger,0,39,0x201);
                put(larger,4,1,0x201);
                larger.resources[0].bytes.resize(400);
                put(larger,0,16,400);
            }
            bytes.resize(extent);
            put(larger,0,17,extent);
            const auto linked = Link::bind(larger,packet);
            const auto wave = linked.evaluate(larger);
            if (wave.exec != 7 || wave.counter != 1 || wave.lanes[1].vgpr[64] != std::bit_cast<Word>(3.f))
                throw std::runtime_error("wrong larger counter evaluation");
            fails("missing_primitive_header",[&]{
                fragment_resource::lookup(larger,fragment_resource::Binding{extent == 3264 ? 0x201u : 0x200u,0,packet},true);
            });
            auto reject = [&](std::string_view why, auto modify) {
                auto bad = larger;
                modify(bad);
                fails(why,[&]{ Link::bind(bad,packet); });
            };
            reject("missing_primitive_header",[](auto& c){ c.resources.erase(c.resources.begin()); });
            reject("missing_primitive_header",[&](auto& c){ put(c,0,22,1u<<16); });
            reject("invalid_primitive_code",[](auto& c){ c.resources[1].bytes.resize(800); });
            reject("invalid_primitive_code",[&](auto& c){ put(c,0,17,extent-4); });
            reject("invalid_counter_registration",[](auto& c){ c.resources[0].bytes.pop_back(); });
            reject("invalid_counter_registration",[&](auto& c){ put(c,0,8,0x30000+144); });
            reject("invalid_counter_registration",[&](auto& c){ put(c,0,41,0x100); });
            reject("invalid_counter_registration",[&](auto& c){ put(c,0,46,0xc8); });
            reject("ambiguous_primitive_header",[&](auto& c){
                auto duplicate = c.resources[0];
                duplicate.address = 0x60000;
                c.resources.push_back(duplicate);
                put(c,9,2,0x60000+96);
                put(c,9,8,0x60000+152);
            });
            reject("ambiguous_counter_resources",[&](auto& c){ put(c,0,46,0x8b); });
            reject("mismatched_counter_resources",[&](auto& c){ put(c,4,5,flags^0x1000); });
            auto stale = larger;
            stale.resources[1].bytes.back() ^= 1;
            fails("stale_counter_program",[&]{ linked.evaluate(stale); });
            stale = larger;
            mode(stale,flags^(1u<<21));
            fails("stale_counter_program",[&]{ linked.evaluate(stale); });
            stale = larger;
            put(stale,8,257*12,std::bit_cast<Word>(4.f));
            fails("stale_counter_draw",[&]{ linked.evaluate(stale); });
        }
        const auto link = Link::bind(capture,packet);
        auto change = [&](std::string_view why, auto modify) {
            auto altered = capture;
            modify(altered);
            fails(why,[&]{ link.evaluate(altered); });
        };
        change("missing_counter_resources",[&](auto& c){ put(c,0,42,0xa); });
        change("missing_counter_resources",[&](auto& c){ put(c,0,44,0xb); });
        change("ambiguous_counter_resources",[&](auto& c){ put(c,0,46,0x8a); });
        change("mismatched_counter_resources",[&](auto& c){ put(c,4,5,flags^0x1000); });
        change("mismatched_counter_resources",[&](auto& c){ put(c,4,7,control^2); });
        change("mismatched_counter_resources",[&](auto& c){ put(c,4,4,0xa); });
        change("missing_primitive_header",[&](auto& c){ put(c,0,22,1u<<16); });
        change("missing_primitive_header",[&](auto& c){ put(c,4,1,0x201); });
        change("missing_primitive_header",[&](auto& c){ put(c,0,8,0x30000+372); });
        change("unsupported_draw",[&](auto& c){ put(c,3,3,1); });
        change("stale_counter_program",[&](auto& c){ c.sequence++; });
        change("stale_counter_program",[&](auto& c){ put(c,1,14+first+delta+12,0x3b808081); });
        change("stale_counter_program",[&](auto& c){ put(c,2,1,0x02002000); });
        change("stale_counter_program",[&](auto& c){ c.commands.words[17]++; });
        // A second valid allocation with the same instructions and mode
        // cannot replace the registered entry. Nor can a different draw
        // packet with an identical register snapshot supply the proof.
        change("stale_counter_program",[&](auto& c) {
            c.resources[1].address = 0x20100;
            put(c,0,4,0x20100);
            put(c,0,39,0x201);
            put(c,4,1,0x201);
        });
        auto later = capture;
        later.commands.words.resize(packet+3);
        later.commands.words.insert(later.commands.words.end(),{0xc0012d00,3,2});
        const auto second_draw = Link::bind(later,packet+3);
        fails("invalid_counter_draw",[&]{ second_draw.evaluate(capture); });
        auto wide = capture;
        put(wide,2,1,0x02002000);
        mode(wide,0x00800017);
        const auto wide_link = Link::bind(wide,packet);
        if (wide_link.mode() != Link::Mode{0,false,true,false} || wide_link.evaluate(wide).exec != 7)
            throw std::runtime_error("incorrect wave64 mode");
        auto empty = capture;
        put(empty,6,1,0x400);
        empty.resources.resize(7); // neither loop view present
        const auto skipped = Link::bind(empty,packet);
        if (skipped.evaluate(empty).counter) throw std::runtime_error("empty linked loop");
        put(empty,6,2,1);
        fails("stale_counter_draw",[&]{ skipped.evaluate(empty); });
        for (Word bits : {1u,2u,3u,16u,32u,48u}) {
            auto altered = capture;
            mode(altered,flags | (bits << 12));
            fails("invalid_loop_float_mode",[&]{ Link::bind(altered,packet); });
        }
        for (Word invalid : {1u,0x7f800000u,0x7fc00000u}) {
            auto altered = capture;
            put(altered,8,257*12,invalid);
            const auto bad = Link::bind(altered,packet);
            fails("invalid_counter_float",[&]{ bad.evaluate(altered); });
        }
    } catch (const Error& e) {
        throw std::runtime_error(std::string("linked counter: ") + e.reason + " at " + std::to_string(e.offset));
    }
    {
        const auto program = both(exact);
        const auto joined = request(program);
        fails("unproven_counter_join",[&]{ plan.validate_join(draw); });
        Word values[1024]{}, vectors[1536*4]{};
        Word counts[]{0x400,1,0x4ff};
        const Snapshot spans[]{memory[0],{0x2000,bytes(counts)},{0x4000,bytes(values)},{0x8000,bytes(vectors)}};
        auto state = draw;
        state.memory = spans;
        for (unsigned j = 0; j < 1536*4; ++j)
            vectors[j] = std::bit_cast<Word>(float(1+j%12));
        for (Word stride : {0u,1u,2u,3u}) {
            scalar[0] = stride;
            const bool narrow = stride <= 1;
            std::fill_n(values,1024,0);
            values[stride] = 2;
            for (unsigned k = 0; k < 255; ++k) values[4+255*stride+k] = k+1;
            const auto proof = joined.validate_join(state);
            const auto wave = joined.evaluate_join(state,proof,0,64,0);
            if (proof.iterations != 256 || proof.active_vertices != 2 ||
                proof.selected.size() != 3+256*(narrow ? 14 : 15) ||
                wave.exec != 7 || wave.counter != 255 || wave.vcc_lo != stride*254 ||
                wave.scc != false || wave.saved_exec != 22 || wave.pending.any() ||
                wave.lanes[3].known.any())
                throw std::runtime_error("incorrect stride selection or join mask");
            for (unsigned n = 0; n < 3; ++n) {
                const auto& lane = wave.lanes[n];
                const auto count = counts[n]&255, base = counts[n]>>8;
                if (!lane.known[50] || lane.vgpr[50] != count || lane.vgpr[51] != base ||
                    lane.vgpr[52] != base+stride*count || lane.written[50] || lane.written[51] ||
                    lane.written[52] || lane.written[80] != (n && narrow) ||
                    lane.written[32] != (n && !narrow) || lane.written[5] ||
                    (n && lane.vgpr[narrow ? 92 : 60] != std::bit_cast<Word>(n == 1 ? 1.f : 127.5f)))
                    throw std::runtime_error("incorrect join live-outs");
                const unsigned sum = n == 0 ? 0 : n == 1 ? 2 : 255*128;
                for (unsigned j = 0; j < 12; ++j) {
                    const unsigned component = j == 11 ? 3 : j+(j >= 3);
                    if (!lane.written[64+j] ||
                        lane.vgpr[64+j] != std::bit_cast<Word>(float(sum*(1+component))/2))
                        throw std::runtime_error("incorrect join component");
                }
            }
            auto stale = proof;
            stale.join->alternate.updates[0].factor_first = false;
            fails("stale_counter_draw",[&]{ joined.evaluate_join(state,stale,0,64,0); });
            fails("invalid_loop_float_mode",[&]{ joined.evaluate_join(state,proof,0,32,{}); });
            values[4+255*stride+254]++;
            fails("stale_counter_draw",[&]{ joined.recheck(state,proof); });
        }
        scalar[0] = 1;
        counts[2] = 0;
        values[0] = 512;
        fails("counter_index_bounds",[&]{ joined.validate_join(state); });
        values[0] = 0xffffffff;
        fails("counter_index_bounds",[&]{ joined.validate_join(state); });
        values[0] = 0;
        values[1] = 2;
        vectors[0] = 1;
        const auto bad = joined.validate_join(state);
        fails("invalid_counter_float",[&]{ joined.evaluate_join(state,bad,0,32,0); });
        // Two distinct records and reversed operands. The separately
        // rounded second product cancels the first exactly.
        auto normalized = program;
        normalized[first+delta+12] = normalized[split+17+18] = 0x3b808081;
        const auto scaled = request(normalized);
        counts[1] = 2;
        values[1] = 1;
        values[2] = 255;
        values[3] = 3;
        vectors[0] = 0xbc54073c;
        vectors[12] = 0x3f8ccccd;
        const auto result = scaled.evaluate_join(state,scaled.validate_join(state),0,32,0);
        if (result.lanes[1].vgpr[64] || result.lanes[1].vgpr[92] != 0x3c40c0c2 ||
            result.lanes[1].vgpr[80] != vectors[12])
            throw std::runtime_error("alternate record or product rounding");
        counts[1] = 0;
        state.memory = state.memory.first(2);
        const auto empty = joined.evaluate_join(state,joined.validate_join(state),0,32,0);
        if (empty.exec != 7 || empty.counter || empty.scc || empty.vcc_lo ||
            empty.lanes[1].written.count() != 12 || empty.lanes[1].known.count() != 15)
            throw std::runtime_error("zero trip join");
        const auto start = split+17;
        auto reject_join = [&](const Code& changed) {
            const auto other = request(changed);
            fails("unproven_counter_join",[&]{ other.validate_join(state); });
        };
        for (auto [pos,mask] : {std::pair{split,1u}, {split+1,1u}, {start-2,0x200u},
                {start-1,1u}, {start+1,1u}, {start+2,1u}, {start+5,0x20000u},
                {start+7,0x10000u}, {start+10,3u}, {start+12,512u}, {start+13,1u},
                {start+15,(84u^81u)<<17}, {start+17,(92u^88u)<<17}, {start+18,1u},
                {start+25,1u}, {start+26,0x68000000u}, {start+29,1u}, {start+34,1u},
                {program.size()-2,1u}, {program.size()-1,2u}}) {
            auto changed = program;
            changed[pos] ^= mask;
            reject_join(changed);
        }
        auto swapped = program;
        swapped[start+26] ^= 1u << 17;
        swapped[start+27] ^= 1u << 17;
        reject_join(swapped);
        scalar[0] = 3;
    }
    {
        // Independent oracle: each component is constant across records,
        // so the reference is an integer arithmetic series times 1/2.
        Word vectors[1536*4]{};
        for (unsigned j = 0; j < 1536*4; ++j)
            vectors[j] = std::bit_cast<Word>(float(j%12+1));
        const Snapshot ranges[]{memory[0],memory[1],memory[2],{0x8000,bytes(vectors)}};
        auto linked = draw;
        linked.memory = ranges;
        const auto prior = plan.validate(linked);
        const auto result = plan.evaluate_wave(linked,prior,0,32,0);
        if (result.exec != 7 || result.counter != 255 || result.saved_exec != 22 ||
            result.scc != false || result.vcc_lo != 3*254 || result.pending.any())
            throw std::runtime_error("counter EXEC or scalar exit mismatch");
        constexpr unsigned components[]{0,1,2,4,5,6,7,8,9,10,11,3};
        for (unsigned n = 0; n < 3; ++n) {
            const auto& lane = result.lanes[n];
            const unsigned sum = n == 0 ? 0 : n == 1 ? 1 : (700+954)*255/2;
            for (unsigned j = 0; j < 12; ++j) {
                const auto expected = std::bit_cast<Word>(float(sum*(1+components[j]))/2);
                if (!lane.written[64+j] || lane.vgpr[64+j] != expected)
                    throw std::runtime_error("wrong record component or counter weight");
            }
            if (lane.written.count() != (n ? 25 : 12) || lane.written[50] ||
                lane.written[51] || lane.written[52] || lane.written[32] != bool(n) ||
                (n && (lane.vgpr[33] != std::bit_cast<Word>(2.f) ||
                       lane.vgpr[60] != std::bit_cast<Word>(n == 1 ? .5f : 477.f))))
                throw std::runtime_error("wrong counter live registers");
        }
        if (result.lanes[3].written.any()) throw std::runtime_error("inactive lane written");
        fails("invalid_loop_float_mode",[&]{ plan.evaluate_wave(linked,prior,0,32,{}); });
        fails("invalid_loop_float_mode",[&]{ plan.evaluate_wave(linked,prior,0,32,1); });
        fails("unproven_counter_wave",[&]{ plan.evaluate_wave(linked,prior,1,32,0); });
        fails("unproven_counter_wave",[&]{ plan.evaluate_wave(linked,prior,0,16,0); });
        vectors[1533*4-1]++;
        fails("stale_counter_draw",[&]{ plan.evaluate_wave(linked,prior,0,32,0); });
        vectors[1533*4-1]--;
        for (Word bad : {1u,0x7f800000u,0x7fc00000u,0x7f7fffffu}) {
            const auto old = vectors[1533*4-1];
            vectors[1533*4-1] = bad;
            const auto evidence = plan.validate(linked);
            fails("invalid_counter_float",[&]{ plan.evaluate_wave(linked,evidence,0,32,0); });
            vectors[1533*4-1] = old;
        }

        // A normal input can still produce a mode-sensitive product.
        vectors[768*4] = 0x00800000;
        const auto tiny = plan.validate(linked);
        fails("invalid_counter_float",[&]{ plan.evaluate_wave(linked,tiny,0,32,0); });
        vectors[768*4] = std::bit_cast<Word>(1.f);

        // Swap the first and final destinations and reverse the first
        // operands. A positional implementation would still write v64.
        const auto mac = second+delta+7;
        auto shuffled = exact;
        shuffled[mac] = 0x3e000100 | (75u << 17) | (32u << 9) | 60u;
        shuffled[edge+delta-1] ^= (75u ^ 64u) << 17;
        const auto alt = request(shuffled);
        fails("stale_counter_draw",[&]{ alt.evaluate_wave(linked,prior,0,32,0); });
        const auto mapped = alt.evaluate_wave(linked,alt.validate(linked),0,64,0);
        if (mapped.lanes[1].vgpr[75] != std::bit_cast<Word>(.5f) ||
            mapped.lanes[1].vgpr[64] != std::bit_cast<Word>(2.f))
            throw std::runtime_error("lost MAC operand mapping");
        for (auto pos : {mac,seed+delta-1}) {
            auto altered = exact;
            altered[pos] ^= pos == mac ? 0x68000000u : 1u; // FMAC or nonzero seed
            const auto other = request(altered);
            const auto evidence = other.validate(linked);
            fails("unproven_counter_wave",[&]{ other.evaluate_wave(linked,evidence,0,32,0); });
        }

        // Binary32 1/255. The rounded second product exactly cancels
        // the first. Fusing it with the accumulator leaves a residual.
        auto normalized = exact;
        normalized[first+delta+12] = 0x3b808081;
        const auto scaled = request(normalized);
        fails("stale_counter_draw",[&]{ scaled.evaluate_wave(linked,prior,0,32,0); });
        linked.vertex_count = 1;
        packed[0] = 0x402;
        table[10] = 255;
        table[11] = 3;
        vectors[768*4] = 0xbc54073c;
        vectors[771*4] = 0x3f8ccccd;
        const auto rounded = scaled.evaluate_wave(linked,scaled.validate(linked),0,32,0);
        if (rounded.lanes[0].vgpr[64] != 0 || rounded.lanes[0].vgpr[60] != 0x3c40c0c2)
            throw std::runtime_error("contracted MAC or wrong scale");
        packed[0] = 0x401;
        for (auto [weight,expected] : {std::pair{0x1000001u,0x47808081u},
                                       {0x1000003u,0x47808083u},{0xffffffffu,0x4b808081u}}) {
            table[7] = weight;
            const auto converted = scaled.evaluate_wave(linked,scaled.validate(linked),0,32,0);
            if (converted.lanes[0].vgpr[60] != expected)
                throw std::runtime_error("weight was not rounded as unsigned before scaling");
        }
        table[7] = 1;
        table[10] = 2;
        table[11] = 1;
        packed[0] = 0;
        vectors[768*4] = std::bit_cast<Word>(1.f);
        // Exercise bit 63, then advance over the first wave's transcript
        // to a partial wave with the same selected input.
        Word counts[65]{};
        counts[63] = counts[64] = 0x401;
        auto roots = users;
        roots[22] = 65;
        const Snapshot waves[]{memory[0],{0x2000,bytes(counts)},memory[2],ranges[3]};
        VertexState two{.users=roots,.memory=waves,.vertex_count=65};
        const auto pair = plan.validate(two);
        const auto head = plan.evaluate_wave(two,pair,0,64,0);
        const auto tail = plan.evaluate_wave(two,pair,64,64,0);
        if (head.exec != UINT64_MAX || tail.exec != 1 || head.counter != 1 || tail.counter != 1 ||
            head.lanes[62].written[32] || head.lanes[63].vgpr[64] != std::bit_cast<Word>(.5f) ||
            head.lanes[63].vgpr != tail.lanes[0].vgpr || tail.lanes[1].written.any())
            throw std::runtime_error("wrong counter wave boundary");
    }
    // A single early step cannot establish safety at the end of the draw.
    // The 0/1/255 lanes select one packed word each plus 256 sets of
    // three scalar words and three full records, in issue order.
    const auto whole = plan.validate(draw);
    if (whole.vertices != 3 || whole.active_vertices != 2 || whole.iterations != 256 ||
        whole.selected.size() != 3+256*15 || whole.selected[0] || whole.selected[1] != packed[1] ||
        whole.selected[17] != packed[2] || whole.selected.back() != records[1533*4-1])
        throw std::runtime_error("incomplete contiguous counter draw");
    plan.recheck(draw,whole);
    table[1023]++; // final weight, not used to compute any record address
    fails("stale_counter_draw",[&]{ plan.recheck(draw,whole); });
    table[1023]--;
    records[1533*4-1]++;
    fails("stale_counter_draw",[&]{ plan.recheck(draw,whole); });
    records[1533*4-1]--;
    records[1533*4]++; // outside the selected records
    plan.recheck(draw,whole);
    records[1533*4]--;
    users[18] = 1532; // last record of iteration 254 only
    (void)plan.step(draw,2,253);
    fails("counter_index_bounds",[&]{ plan.validate(draw); });
    users[18] = 1536;
    table[5+3*254] = 1u << 24;
    fails("counter_index_bounds",[&]{ plan.recheck(draw,whole); });
    table[5+3*254] = 1;
    users[0] = users[16];
    fails("counter_view_alias",[&]{ plan.validate(draw); });
    users[0] = 0x4000;
    auto rebound = draw;
    rebound.memory = std::span(memory).first(3);
    fails("missing_range",[&]{ plan.recheck(rebound,whole); });
    rebound.memory = std::span(memory).first(2);
    fails("missing_range",[&]{ plan.recheck(rebound,whole); });
    // Retry with new backing storage. A valid but changed middle
    // iteration must be observed even if both endpoints still match.
    Word replacement[1024];
    std::copy_n(table,1024,replacement);
    const Snapshot fresh[]{memory[0],memory[1],{0x4000,bytes(replacement)},memory[3]};
    rebound.memory = fresh;
    replacement[769+127]++;
    fails("stale_counter_draw",[&]{ plan.recheck(rebound,whole); });
    replacement[769+127]--;
    plan.recheck(rebound,whole);
    plan.recheck(draw,whole);
    rebound = draw;
    ++rebound.base;
    fails("stale_counter_draw",[&]{ plan.recheck(rebound,whole); });
    rebound = draw;
    rebound.vertex_count = 2;
    fails("stale_counter_draw",[&]{ plan.recheck(rebound,whole); });
    rebound.vertex_count = 0;
    fails("invalid_counter_draw",[&]{ plan.validate(rebound); });
    rebound = draw;
    rebound.fixture = memory;
    fails("invalid_counter_draw",[&]{ plan.validate(rebound); });
    // Exercise the snapshot transition independently of the translator.
    // Outer and inner snapshots differ because the initializer moves lie
    // between the stride branch and the local EXEC save.
    struct Arm {
        unsigned target, before;
        bool local_exec{}, alternate_end{};
    };
    const std::array<Arm,2> incoming{{{104,9},{100,0,true}}};
    auto arms = incoming;
    if (plan.bypass(draw,nullptr,arms) || plan.bypass(draw,&whole,arms))
        throw std::runtime_error("unverified or nonempty counter bypass");
    auto early = draw;
    early.memory = std::span(memory).first(2);
    scalar[0] = 1;
    const auto stride_skip = plan.validate(early);
    fails("unproven_counter_wave",[&]{ plan.evaluate_wave(early,stride_skip,0,32,0); });
    if (!plan.bypass(early,&stride_skip,arms) || arms[0].before != 9 || arms[1].before != 9)
        throw std::runtime_error("stride bypass ran initializers");
    arms = incoming;
    arms[0].target += 4;
    if (plan.bypass(early,&stride_skip,arms)) throw std::runtime_error("skipped extra suffix");
    arms = incoming;
    auto invalid = early;
    invalid.fixture = early.memory;
    fails("invalid_counter_draw",[&]{ plan.bypass(invalid,&stride_skip,arms); });
    invalid = early;
    invalid.vertex_count = 0;
    fails("invalid_counter_draw",[&]{ plan.bypass(invalid,&stride_skip,arms); });
    invalid = early;
    invalid.memory = early.memory.first(1);
    fails("missing_range",[&]{ plan.bypass(invalid,&stride_skip,arms); });
    packed[2] ^= 256;
    fails("stale_counter_draw",[&]{ plan.bypass(early,&stride_skip,arms); });
    packed[2] ^= 256;
    scalar[0] = 3;
    packed[1] = packed[2] = 0x400;
    const auto empty_counts = plan.validate(early);
    fails("stale_counter_draw",[&]{ plan.bypass(early,&stride_skip,arms); });
    if (arms[0].before != 9 || arms[1].before != 0 || !plan.bypass(early,&empty_counts,arms) ||
        arms[0].before != 0 || arms[1].before != 0)
        throw std::runtime_error("empty counts lost initializer state");
    packed[1] = 0x401;
    packed[2] = 0x4ff;

    // An explicit prior must be checked again. Replay can also prove an
    // empty draw directly from its immutable inputs on each translation.
    auto lower_counter = [](const Code& ops, auto state, const VertexCounterRequest::Draw* proof) {
        state.counter_draw = proof;
        auto code = fixture(16,7);
        code.insert(code.begin()+14,ops.begin(),ops.end());
        return vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),state);
    };
    auto linked_controls = [&](auto state) {
        auto live = exact;
        // v32 survives the speculative index adds. v64 is initialized
        // only when the stride branch falls through. Consume both,
        // select on incoming SCC, then save and restore full EXEC.
        live.insert(live.begin()+3,{0x7e400287,0x7e800289});
        live.insert(live.end(),{0x7e0a0320,0x7e0c0340,0x85068182,0xbe86047e,0xbefe0406});
        for (Word stride : {0u,1u,3u}) {
            scalar[0] = stride;
            packed[1] = stride > 1 ? 0x400 : 0x401;
            packed[2] = stride > 1 ? 0x400 : 0x4ff;
            const auto prior = plan.validate(state);
            const auto stage = lower_counter(live,state,&prior);
            auto linked = state;
            linked.base = 0x10000;
            const auto fresh = lower_counter(live,linked,nullptr);
            if (fresh.source != stage.source || fresh.buffers.size() != 1 || fresh.reads.size() != 1)
                throw std::runtime_error("fresh draw differed from rechecked empty draw");
            if (stage.buffers.size() != 1 || stage.reads.size() != 1 ||
                !stage.source.contains(" > 1u) ? 2u : 1u") || !stage.source.contains(" = r0;") ||
                !stage.source.contains(stride > 1 ? " = r6;" : " = r1;"))
                throw std::runtime_error("linked counter bypass lost incoming state");
            packed[2] ^= 256;
            fails("stale_counter_draw",[&]{ lower_counter(live,state,&prior); });
            packed[2] ^= 256;
        }
        // A newly active final vertex must reject the old proof
        // before requesting a conditional range from this snapshot.
        packed[2] = 0x4ff;
        auto active = state;
        active.base = 0x10000;
        bool blocked = false;
        try { (void)lower_counter(live,active,nullptr); }
        catch (const VertexCounterRequest&) { blocked = true; }
        if (!blocked) throw std::runtime_error("fresh draw ignored late active vertex");
        fails("stale_counter_draw",[&]{ lower_counter(live,state,&empty_counts); });
        packed[1] = 0x401;
        state.fixture = state.memory;
        fails("invalid_counter_draw",[&]{ lower_counter(live,state,&empty_counts); });
        for (const auto* proof : {&whole,static_cast<const VertexCounterRequest::Draw*>(nullptr)}) {
            try { (void)lower_counter(live,draw,proof); }
            catch (const VertexCounterRequest&) { continue; }
            throw std::runtime_error("lowered unproven counter loop");
        }
    };
    linked_controls(early);
    auto blocked_split = [&](const Code& code, auto state) {
        try { (void)lower_counter(code,state,nullptr); }
        catch (const VertexCounterRequest&) { return; }
        throw std::runtime_error("lowered unproved split");
    };
    {
        auto live = both(exact);
        // Give the incoming low word and both arms' scratch registers
        // nonzero values. The saved EXEC pair must be usable at the join.
        live.insert(live.begin()+3,{0xbeea0387,0x7e400289,0x7ea0028b,0x7e80028d});
        live.insert(live.end(),{0x7e0a0320,0x7e0c0350,0x7e0e0340,0x7e12026a,
                                0x7e14026b,0x85068182,0xbefe0416});
        const auto split_plan = request(live);
        // Beyond both possible wave sizes. No conditional ranges or
        // usable conditional descriptors are supplied.
        Word counts[130]{};
        counts[129] = 0x123400;
        auto roots = users;
        roots[0] = roots[16] = 0;
        roots[22] = 130;
        const Snapshot spans[]{memory[0],{0x2000,bytes(counts)}};
        VertexState state{.base=0x10000,.users=roots,.memory=spans,.vertex_count=130};
        for (Word stride : {0u,1u,2u,UINT32_MAX}) {
            scalar[0] = stride;
            const auto prior = split_plan.validate_join(state);
            const auto stage = lower_counter(live,state,&prior);
            const auto fresh = lower_counter(live,state,nullptr);
            if (stage.source != fresh.source || stage.buffers.size() != 1 || stage.reads.size() != 1 ||
                !stage.source.contains(" > 1u) ? 2u : 1u") || !stage.source.contains(" = 7u;") ||
                !stage.source.contains(" = r0;") || !stage.source.contains(" = r1;") ||
                !stage.source.contains(" = r7;") || !stage.source.contains("r27 = 0u;"))
                throw std::runtime_error("lost joined scalar or vector state");
            const auto local = split_plan.validate(state);
            fails("stale_counter_draw",[&]{ lower_counter(live,state,&local); });
            fails("stale_counter_draw",[&]{ lower_counter(exact,state,&prior); });
            auto changed = prior;
            changed.join->target += 4;
            fails("stale_counter_draw",[&]{ lower_counter(live,state,&changed); });
            scalar[0] ^= 2;
            fails("stale_counter_draw",[&]{ lower_counter(live,state,&prior); });
            scalar[0] = stride;
            counts[64] ^= 256;
            fails("stale_counter_draw",[&]{ lower_counter(live,state,&prior); });
            counts[64] ^= 256;
            for (Word count : {1u,255u}) {
                counts[129] |= count;
                blocked_split(live,state);
                fails("stale_counter_draw",[&]{ lower_counter(live,state,&prior); });
                fails("stale_counter_draw",[&]{ split_plan.recheck(state,prior); });
                counts[129] &= ~255u;
            }
            auto shorter = state;
            --shorter.vertex_count;
            fails("stale_counter_draw",[&]{ lower_counter(live,shorter,&prior); });
            auto missing = state;
            missing.memory = missing.memory.first(1);
            fails("missing_range",[&]{ lower_counter(live,missing,&prior); });
            auto wrong = live;
            wrong[split+5] ^= 1; // alternate initializer
            blocked_split(wrong,state);
            wrong = live;
            wrong[split+4] ^= 1; // common target
            blocked_split(wrong,state);
        }
        // One word beyond the evidence cap, even with no iterations.
        std::vector<uint8_t> oversized((1u<<24)+4);
        const Snapshot large[]{memory[0],{0x2000,oversized}};
        state.memory = large;
        roots[22] = state.vertex_count = oversized.size()/4;
        scalar[0] = 0;
        fails("counter_evidence_limit",[&]{ lower_counter(live,state,nullptr); });
        scalar[0] = 3;
    }

    {
        // Only the last lane beyond two waves needs the conditional views.
        Word counts[1175]{};
        const Snapshot spans[]{memory[0],{0x2000,bytes(counts)},memory[2],memory[3]};
        auto roots = users;
        roots[22] = 130;
        VertexState many{.users=roots,.memory=std::span(spans).first(2),.vertex_count=130};
        const auto zero = plan.validate(many);
        if (zero.iterations || zero.active_vertices || zero.selected.size() != 130)
            throw std::runtime_error("inactive draw accessed conditional views");
        const auto full = plan.evaluate_wave(many,zero,0,64,0);
        const auto tail = plan.evaluate_wave(many,zero,128,64,0);
        if (full.exec != UINT64_MAX || full.counter || full.scc || full.vcc_lo ||
            full.lanes[63].written.count() != 12 || tail.exec != 3 || tail.lanes[2].written.any())
            throw std::runtime_error("empty counter wave changed state");
        counts[129] = 0x400;
        fails("stale_counter_draw",[&]{ plan.recheck(many,zero); });
        counts[129] = 0x4ff;
        arms = incoming;
        fails("stale_counter_draw",[&]{ plan.bypass(many,&zero,arms); });
        fails("missing_range",[&]{ plan.recheck(many,zero); });
        many.memory = spans;
        const auto last = plan.validate(many);
        if (last.active_vertices != 1 || last.iterations != 255)
            throw std::runtime_error("missed late active vertex");
        roots[2] = 1023;
        fails("counter_index_bounds",[&]{ plan.recheck(many,last); });
        roots[2] = 1024;
        counts[129] = 0x401;
        fails("stale_counter_draw",[&]{ plan.recheck(many,last); });
        counts[129] = 0x4ff;
        plan.recheck(many,last);
        roots[22] = many.vertex_count = 1100;
        std::fill_n(counts,1175,0x4ff);
        fails("counter_evidence_limit",[&]{ plan.validate(many); });
        scalar[0] = 1;
        roots[22] = many.vertex_count = 1175;
        fails("counter_evidence_limit",[&]{ request(both(exact)).validate_join(many); });
        scalar[0] = 3;
    }
    // A metadata DWORD selects vertex versus instance, the table entry,
    // and a nonzero packed offset. Use different roots and temporaries
    // from the direct ID case. Neither raw read occupies the stride slot.
    for (bool vote : {false,true}) {
        Code selected{
            0xf40001d0,0xfa000004,          // s7 from s32:33 + 4
            0xbea803ff,0x204,0xbea903ff,0,
            0xf4200106,0xfa000000,0xbf8cc07f,    // s4 from s12:15
            0x9386ff07,0xc000e,0x93eaff07,0x1001a,0x876b9f07,
            0xbf066a80,0x8580807e,0x8f6a846b,0xd501000a,0x20b08,
            0xf4080011,0xd4000000};        // s0:3 from s34:35 + VCC_LO
        if (vote) selected.insert(selected.end(),{0xbf088104,0x859c807e});
        const auto drain = selected.size();
        selected.insert(selected.end(),{0xbf8cc07f,0x876bff03,0xfff80000,
            0x93a4ff07,0x70007,0x8f6a8c24,0x88256a6b,0x93eaff07,0x20005,
            0x98eaff6a,0xc0000,0x94ea6a28,0x886a6a25,0xbf068024,0x85036a03,
            vote ? 0xbeea041cu : 0xbf088104u,0xe0002000,0x06000a0a});
        const auto vm_wait = selected.size();
        selected.insert(selected.end(),exact.begin()+6,exact.end());
        if (vote) selected[vm_wait+7] ^= 0x20000; // uniform VCCZ instead of SCC0
        const auto indirect = request(selected);
        std::array<Word,28> bank{};
        std::copy(users.begin(),users.end(),bank.begin());
        bank[24] = 0x1800;
        bank[26] = 0x1900;
        Word key[]{0,(4u << 14) | 2};
        Word descriptor_words[]{0x2000,8u << 16,3,0x14204};
        Word stream[]{91,0,92,0x401,93,0x4ff};
        const Snapshot regions[]{memory[0],{0x1800,bytes(key)},{0x1920,bytes(descriptor_words)},
                                 {0x2000,bytes(stream)},memory[2],memory[3]};
        VertexState linked{.users=bank,.memory=regions,.vertex_count=3};
        const auto computed_draw = indirect.validate(linked);
        const auto branch = request(both(selected));
        scalar[0] = 1;
        auto one = linked;
        one.vertex_count = 2;
        const auto taken = branch.validate_join(one);
        if (taken.join->vote != vote || taken.iterations != 1 || taken.selected.size() != 16)
            throw std::runtime_error("incorrect stride predicate");
        scalar[0] = 3;
        fails("stale_counter_draw",[&]{ branch.recheck(one,taken); });
        auto empty_link = linked;
        empty_link.base = 0x10000;
        empty_link.memory = empty_link.memory.first(4);
        const auto split_code = both(selected);
        for (Word stride : {0u,1u,3u}) {
            scalar[0] = stride;
            stream[3] = stream[5] = 0x400;
            const auto prior = branch.validate_join(empty_link);
            const auto fresh = lower_counter(split_code,empty_link,nullptr);
            if (fresh.buffers.size() != 1 || fresh.reads.size() != 3 ||
                fresh.source != lower_counter(split_code,empty_link,&prior).source)
                throw std::runtime_error("wrong selected join");
            key[1] ^= 1u << 31;
            fails("stale_counter_draw",[&]{ lower_counter(split_code,empty_link,&prior); });
            key[1] ^= 1u << 31;
            stream[5]++;
            blocked_split(split_code,empty_link);
        }
        stream[3] = 0x401;
        stream[5] = 0x4ff;
        const auto proof = indirect.step(linked,2,254);
        if (!proof.selection || proof.selection->table_offset != 32 ||
            proof.indices != plan.step(draw,2,254).indices || proof.packed != 0x4ff ||
            !proof.active || indirect.step(linked,1,1).active)
            throw std::runtime_error("wrong computed counter input");
        auto limited_draw = linked;
        limited_draw.memory = limited_draw.memory.first(4);
        if (indirect.step(limited_draw,0,0).active)
            throw std::runtime_error("empty computed lane requested loop views");
        scalar[0] = 1;
        if (indirect.step(limited_draw,1,0).active)
            throw std::runtime_error("computed branch ignored the stride");
        auto computed_skip = [&](auto state) {
            const auto prior = indirect.validate(state);
            const auto stage = lower_counter(selected,state,&prior);
            if (stage.buffers.size() != 1 || stage.reads.size() != 3)
                throw std::runtime_error("computed bypass changed selected views");
        };
        computed_skip(limited_draw);
        scalar[0] = 3;
        fails("missing_range",[&]{ indirect.step(limited_draw,1,0); });
        limited_draw.memory = limited_draw.memory.first(2);
        fails("missing_range",[&]{ indirect.step(limited_draw,1,0); });
        key[1] += 4u << 14; // offset reaches the next record
        fails("buffer_bounds",[&]{ indirect.step(linked,1,0); });
        key[1] -= 4u << 14;
        bank[24] = 0x2000; // first packed word is also a valid key of zero
        bank[26] = 0x1920;
        fails("counter_view_alias",[&]{ indirect.step(linked,1,0); });
        bank[24] = 0x1800;
        bank[26] = 0x1900;
        key[1] |= 1u << 26;
        fails("unproven_counter_instance",[&]{ indirect.step(linked,1,0); });
        key[1] ^= 1u << 26;
        key[1] |= 1u << 31;
        fails("stale_counter_draw",[&]{ indirect.recheck(linked,computed_draw); });
        fails("stale_counter_step",[&]{ indirect.recheck(linked,proof); });
        key[1] ^= 1u << 31;
        key[1] ^= 1;
        fails("missing_range",[&]{ indirect.recheck(linked,proof); });
        key[1] ^= 1;
        bank[27] = 0x10000;
        fails("buffer_overflow",[&]{ indirect.step(linked,1,0); });
        bank[27] = 0;
        linked.vertex_count = 2;
        fails("invalid_counter_draw",[&]{ indirect.recheck(linked,proof); });
        linked.vertex_count = 3;
        indirect.recheck(linked,proof);
        for (auto pos : {size_t(8),drain,vm_wait}) {
            auto bad = selected;
            bad[pos] |= pos == vm_wait ? 1u : 0x100u;
            auto program = fixture(16,7);
            program.insert(program.begin()+14,bad.begin(),bad.end());
            try { (void)translate(program); }
            catch (const VertexCounterRequest&) { throw; }
            catch (const std::runtime_error&) { continue; }
            throw std::runtime_error("accepted pending packed input");
        }
        auto stale = selected;
        stale[vote ? drain-2 : vm_wait-3] ^= 0x100; // changed branch threshold
        reject_request(stale);
        stale = selected;
        stale[12] ^= 1; // different selector bit
        reject_request(stale);
        stale = selected;
        stale[18] ^= 13; // use the vertex on both edges
        reject_request(stale);
        if (vote) continue;
        // Issue X during the next selector, and optionally XYZ during
        // the third. The packed key can be word one of a paired read.
        for (Word pending : {1u,2u}) {
            Code multi{pending == 1 ? 0xf4000ad0u : 0xf4040a90u,
                       pending == 1 ? 0xfa000004u : 0xfa000000u,
                       0xf4000b10,0xfa000008}; // s43 (or s42:43), s44
            multi.insert(multi.end(),selected.begin()+2,selected.begin()+8);
            multi[9] = 0xfa000004; // stride at byte four, not word zero
            multi.insert(multi.end(),{0xf428040a,0xfa000040}); // s16:19
            if (pending == 1) // same prefix slot, lower offset
                multi.insert(multi.end(),{0xf4300c0a,0xfa000000});
            multi.push_back(0xbf8cc07f);
            auto control = [&](Word reg) {
                const auto start = multi.size();
                multi.insert(multi.end(),selected.begin()+drain,selected.begin()+vm_wait-3);
                for (auto j : {3,7}) multi[start+j] += reg-7;
            };
            const auto start = multi.size();
            multi.insert(multi.end(),selected.begin()+9,selected.begin()+drain);
            for (auto j : {0,2,4}) multi[start+j] += 43-7;
            control(43);
            const auto second_key = multi.size();
            multi.insert(multi.end(),{0x93a6ff2c,0xc000e,0x93ebff2c,0x1001a,0x87279f2c,
                0xbf066b80,0xe0002000,0x06000a0a,0x8580807e,0x8f6b8427,
                0xd5010001,0x20b08,0xf4080011,0xd6000000});
            const auto table_wait = multi.size();
            control(44);
            if (pending == 2) {
                multi.insert(multi.end(),{0x93a7ff2a,0xc000e,0xe0082000,0x26000c01,
                    0x93ebff2a,0x1001a,0x872d9f2a,0xbf066b80,0x85ea807e,
                    0x8f2e842d,0x02020b08,0xf4080011,0x5c000000});
                control(42);
            }
            multi.insert(multi.end(),{0xbf088104,0xe0082000,pending == 1 ? 0x26000c01u : 0x27000f01u});
            const auto partial = multi.size();
            multi.insert(multi.end(),exact.begin()+6,exact.end());
            multi[partial] |= pending;
            const auto check = request(multi);
            Word keys[]{4,key[1],3};
            Word extra[20]{}, xyz[12]{}, other[12]{};
            scalar[0] = 1;
            scalar[1] = 3;
            Word entries[]{0x2400,16u << 16,3,0x4dfac,0x2800,16u << 16,3,0x4dfac};
            bank[12] = 0x1400;
            bank[13] = 16u << 16;
            bank[14] = 5;
            bank[15] = 0x4dfac;
            const Snapshot ranges[]{memory[0],{0x1800,bytes(keys)},regions[2],regions[3],
                {0x1930,bytes(entries)},{0x1400,bytes(extra)},{0x2400,bytes(xyz)},
                {0x2800,bytes(other)},memory[2],memory[3]};
            VertexState state{.users=bank,.memory=ranges,.vertex_count=3};
            const auto result = check.step(state,2,254);
            if (!result.active || result.indices != proof.indices || result.selection != proof.selection ||
                result.later.size() != pending || result.later.front().table_offset != 48 ||
                (pending == 2 && result.later.back().key_offset != 0))
                throw std::runtime_error("wrong interleaved key");
            check.recheck(state,result);
            const auto overlap_draw = check.validate(state);
            auto mixed = state;
            mixed.vertex_count = 2;
            for (unsigned j = 768*4; j < 771*4; ++j) records[j] = std::bit_cast<Word>(2.f);
            const auto active = check.evaluate_wave(mixed,check.validate(mixed),0,32,0);
            const auto pair = request(both(multi));
            scalar[1] = 1;
            xyz[0] = 123;
            other[1] = 456;
            auto single = mixed;
            single.vertex_count = 1;
            const auto waiting = pair.evaluate_join(single,pair.validate_join(single),0,32,0);
            if (waiting.pending.count() != pending*3 || !waiting.pending[12] ||
                waiting.lanes[0].vgpr[12] != 123 || waiting.lanes[0].written[12] ||
                (pending == 2 && (!waiting.pending[16] || waiting.lanes[0].vgpr[16] != 456)))
                throw std::runtime_error("lost pending join inputs");
            for (unsigned j = 0; j < 12; ++j) records[j] = std::bit_cast<Word>(2.f);
            const auto ready = pair.evaluate_join(mixed,pair.validate_join(mixed),0,32,0);
            if (ready.pending.any() || ready.lanes[0].vgpr[12] != 123 || ready.lanes[0].written[80] ||
                ready.lanes[1].vgpr[64] != std::bit_cast<Word>(1.f))
                throw std::runtime_error("wrong retirement at mixed join");
            for (unsigned j = 0; j < 12; ++j) records[j] = j+900;
            xyz[0] = other[1] = 0;
            scalar[1] = 3;
            if (active.pending.any() || active.lanes[0].written[32] ||
                active.lanes[1].vgpr[64] != std::bit_cast<Word>(1.f))
                throw std::runtime_error("mixed wave did not retire earlier reads");
            for (unsigned j = 768*4; j < 771*4; ++j) records[j] = j+900;
            xyz[8]++;
            fails("stale_counter_draw",[&]{ check.recheck(state,overlap_draw); });
            fails("stale_counter_step",[&]{ check.recheck(state,result); });
            xyz[8]--;
            const auto changed = pending == 1 ? 0 : 16;
            extra[changed]++;
            fails("stale_counter_step",[&]{ check.recheck(state,result); });
            extra[changed]--;
            keys[2] |= 1u << 26;
            fails("unproven_counter_instance",[&]{ check.step(state,0,0); });
            keys[2] ^= 1u << 26;
            state.memory = state.memory.first(6+pending);
            if (check.step(state,0,0).active) throw std::runtime_error("zero count entered loop");
            fails("missing_range",[&]{ check.step(state,1,0); });
            // The skipped loop contains VM waits. They cannot retire
            // either earlier XYZ load, even on a uniform stride bypass.
            auto split_pending = [&](auto linked) {
                auto use = both(multi);
                use.push_back(0x7e0a030c);
                auto wait = use;
                wait.insert(wait.end()-1,0xbf8c3f70);
                linked.base = 0x10000;
                for (Word stride : {0u,1u,3u}) {
                    scalar[1] = stride;
                    stream[3] = stream[5] = 0x400;
                    const auto prior = pair.validate_join(linked);
                    const auto stage = lower_counter(wait,linked,&prior);
                    if (stage.buffers.size() != 1+pending ||
                        stage.source != lower_counter(wait,linked,nullptr).source)
                        throw std::runtime_error("joined loop bound conditional views");
                    xyz[8]++;
                    fails("stale_counter_draw",[&]{ lower_counter(wait,linked,&prior); });
                    xyz[8]--;
                    stream[5]++;
                    blocked_split(wait,linked);
                    stream[5]--;
                    try { (void)lower_counter(use,linked,&prior); }
                    catch (const LoweringError&) { continue; }
                    throw std::runtime_error("joined loop retired XYZ");
                }
                stream[3] = 0x401;
                stream[5] = 0x4ff;
            };
            split_pending(state);
            auto check_pending = [&](auto linked) {
                auto use = multi;
                use.push_back(0x7e0a030c); // read v12 immediately after restore
                auto wait = use;
                wait.insert(wait.end()-1,0xbf8c3f70);
                for (Word stride : {1u,3u}) {
                    scalar[1] = stride;
                    stream[3] = stride > 1 ? 0x400 : 0x401;
                    stream[5] = stride > 1 ? 0x400 : 0x4ff;
                    const auto prior = check.validate(linked);
                    if (stride > 1) {
                        const auto empty = check.evaluate_wave(linked,prior,0,32,0);
                        if (empty.pending.count() != 3*pending || !empty.pending[12] || empty.counter)
                            throw std::runtime_error("empty wave drained earlier reads");
                    }
                    const auto stage = lower_counter(wait,linked,&prior);
                    if (stage.buffers.size() != 1+pending)
                        throw std::runtime_error("empty loop added conditional views");
                    xyz[8]++;
                    fails("stale_counter_draw",[&]{ lower_counter(wait,linked,&prior); });
                    xyz[8]--;
                    try { (void)lower_counter(use,linked,&prior); }
                    catch (const LoweringError&) { continue; }
                    throw std::runtime_error("skipped counter wait retired XYZ");
                }
                stream[3] = 0x401;
                stream[5] = 0x4ff;
            };
            check_pending(state);
            state.memory = state.memory.first(5+pending);
            fails("missing_range",[&]{ check.step(state,0,0); });
            for (auto pos : {partial,table_wait,second_key+2,second_key+7,second_key+10}) {
                auto bad = multi;
                if (pos == partial) ++bad[pos]; // X still outstanding
                else if (pos == table_wait) bad[pos] |= 0x100;
                else if (pos == second_key+2) --bad[pos]; // flag from s43, index from s44
                else if (pos == second_key+7) bad[pos] ^= 1; // wrong address VGPR
                else bad[pos] = 0xd501000a; // overwrite outstanding packed v10
                auto program = fixture(16,7);
                program.insert(program.begin()+14,bad.begin(),bad.end());
                try { (void)translate(program); }
                catch (const VertexCounterRequest&) { throw; }
                catch (const std::runtime_error&) { continue; }
                throw std::runtime_error("accepted stale overlapping input");
            }
            if (pending == 1) {
                // Generate a separate XY address in v1 from v3. The
                // stride/origin pair and addend share a prefix descriptor.
                Code indexed(multi.begin(),multi.begin()+partial-3);
                indexed[8] = 0xf4240106; // s4:5
                indexed[9] = 0xfa000000;
                indexed.insert(indexed.begin()+10,{0xf4200b86,0xfa000008}); // s46
                const auto alu = indexed.size();
                indexed.insert(indexed.end(),{
                    0x81eb0580,0xe0082000,0x26000c01, // -origin, XYZ
                    0xd76d0003,261u | (46u << 9) | (107u << 18),
                    0x926a8090,0xbf088104,
                    0xd7460001,259u | (130u << 9) | (131u << 18),
                    0x342c0682,0xe0042000,0x80071401, // v22, XY in v20:21
                    0xbf8c3f72});
                indexed.insert(indexed.end(),exact.begin()+7,exact.begin()+13);
                indexed.insert(indexed.end(),{0xbf8c3f70,0x7e1402f9,0x50615,
                                               0x7d8814f9,0x0686806a});
                indexed.insert(indexed.end(),exact.begin()+13,exact.end());
                const auto addressed = request(indexed);
                Word params[]{3,7,8,0}, xy[16*4]{};
                for (unsigned j = 0; j < 16*4; ++j) xy[j] = 200+j;
                auto roots = bank;
                roots[20] = 0x3000;
                roots[21] = 16u << 16;
                roots[22] = 16;
                roots[23] = 0x4dfac;
                const Snapshot input[]{{0x1000,bytes(params)},ranges[1],ranges[2],ranges[3],
                    ranges[4],ranges[5],ranges[6],{0x3000,bytes(xy)},memory[2],memory[3]};
                VertexState lane{.users=roots,.memory=input,.vertex_count=3};
                const auto step = addressed.step(lane,2,254);
                if (!step.active || step.indices != proof.indices || step.xy != VertexCounterRequest::XY{20,8,15} ||
                    step.later.size() != 1 || step.pending_data.size() != 2 ||
                    step.pending_data.back() != VertexCounterRequest::Words{260,261,0,0} ||
                    step.pending_descriptors.back()[0] != 0x3000)
                    throw std::runtime_error("wrong independent XY evidence");
                addressed.recheck(lane,step);
                const auto xy_draw = addressed.validate(lane);
                auto single_xy = lane;
                single_xy.vertex_count = 1;
                const auto arms_xy = request(both(indexed));
                xy[29] |= 17u << 16;
                const auto drained = arms_xy.evaluate_join(single_xy,arms_xy.validate_join(single_xy),0,32,0);
                if (drained.pending.any() || drained.lanes[0].vgpr[21] != xy[29] ||
                    drained.lanes[0].vgpr[10] != 17 || drained.lanes[0].written[10])
                    throw std::runtime_error("wrong XY live-outs");
                auto use_xy = both(indexed);
                use_xy.insert(use_xy.end(),{0x7e0a0315,0x7e0c030a}); // retired Y and extracted high half
                single_xy.base = 0x10000;
                single_xy.memory = single_xy.memory.first(8);
                for (Word stride : {0u,1u,3u}) {
                    params[0] = stride;
                    const auto prior = arms_xy.validate_join(single_xy);
                    const auto fresh = lower_counter(use_xy,single_xy,nullptr);
                    if (fresh.buffers.size() != 3 ||
                        fresh.source != lower_counter(use_xy,single_xy,&prior).source)
                        throw std::runtime_error("joined XY read changed bindings");
                    xy[29]++;
                    fails("stale_counter_draw",[&]{ lower_counter(use_xy,single_xy,&prior); });
                    xy[29]--;
                }
                xy[29] &= 65535;
                xy[62]++; // untouched Z
                addressed.recheck(lane,xy_draw);
                addressed.recheck(lane,step);
                for (auto* word : {&xy[60],&xy[61],&params[1]}) {
                    ++*word;
                    fails("stale_counter_draw",[&]{ addressed.recheck(lane,xy_draw); });
                    fails("stale_counter_step",[&]{ addressed.recheck(lane,step); });
                    --*word;
                }
                --params[2];
                fails("stale_counter_step",[&]{ addressed.recheck(lane,step); });
                ++params[2];
                const auto middle = addressed.step(lane,1,0);
                roots[22]--;
                fails("stale_counter_step",[&]{ addressed.recheck(lane,middle); });
                fails("counter_index_bounds",[&]{ addressed.step(lane,2,0); });
                roots[22]++;
                roots[23] = 0x14204;
                fails("unsupported_buffer_control",[&]{ addressed.step(lane,0,0); });
                roots[23] = 0x4dfac;
                roots[20] = 0x2400;
                roots[22] = 3;
                fails("counter_view_alias",[&]{ addressed.step(lane,0,0); });
                roots[20] = 0x3000;
                roots[22] = 16;
                lane.memory = std::span(input).first(8);
                const auto inactive = addressed.step(lane,0,0);
                if (inactive.active || !inactive.xy || inactive.xy->index != 7 || addressed.step(lane,1,1).active)
                    throw std::runtime_error("XY changed inactive lane");
                params[0] = 1;
                const auto skipped = addressed.validate(lane);
                if (skipped.iterations || skipped.selected.size() != 18)
                    throw std::runtime_error("skipped draw lost earlier reads");
                xy[61]++;
                fails("stale_counter_draw",[&]{ addressed.recheck(lane,skipped); });
                xy[61]--;
                roots[22]--;
                fails("counter_index_bounds",[&]{ addressed.validate(lane); });
                roots[22]++;
                if (addressed.step(lane,2,0).active) throw std::runtime_error("ignored stride guard");
                params[0] = 3;
                fails("missing_range",[&]{ addressed.step(lane,1,0); });
                for (auto [origin,bias] : {std::pair{9u,8u}, {0u,1u << 30}, {0u,UINT32_MAX}}) {
                    params[1] = origin;
                    params[2] = bias;
                    fails("counter_index_bounds",[&]{ addressed.step(lane,bias == UINT32_MAX ? 1 : 0,0); });
                }
                params[1] = 7;
                params[2] = 8;
                lane.memory = lane.memory.first(7);
                params[0] = 1;
                fails("missing_range",[&]{ addressed.recheck(lane,skipped); });
                fails("missing_range",[&]{ addressed.step(lane,0,0); });

                auto refuse = [&](const Code& bad) {
                    auto program = fixture(16,7);
                    program.insert(program.begin()+14,bad.begin(),bad.end());
                    try { (void)translate(program); }
                    catch (const VertexCounterRequest&) { throw; }
                    catch (const std::runtime_error&) { return; }
                    throw std::runtime_error("accepted unverified XY address");
                };
                for (auto [pos,mask] : {std::pair{0u,256u}, // negate stride
                        {4u,(46u ^ 43u) << 9}, // key instead of addend
                        {6u,256u}, {8u,512u}, {8u,1u << 18}, // threshold, shift, constant
                        {9u,(22u ^ 1u) << 17}, // overwrite address before issue
                        {10u,0x40000u}, {11u,2u}, // X width, wrong VGPR
                        {12u,1u}, {19u,1u}, // packed or XY still pending
                        {21u,1u}, {22u,512u}}) { // wrong component or comparison
                    auto bad = indexed;
                    bad[alu+pos] ^= mask;
                    refuse(bad);
                }
                for (Word reg : {5u,46u}) {
                    auto stale_source = indexed;
                    // The second selector overwrites its offset scratch.
                    stale_source[second_key+2] = 0x9380ff2c | (reg << 16);
                    stale_source[alu+2] = (reg << 24) | 0xc01;
                    refuse(stale_source);
                }
            }
            scalar[0] = 3;
            scalar[1] = 0;
        }
    }
    auto limited = draw;
    limited.memory = limited.memory.first(2);
    if (plan.step(limited,0,0).active || plan.step(limited,1,1).active)
        throw std::runtime_error("inactive lane required a loop view");
    fails("missing_range",[&]{ plan.step(limited,1,0); });
    limited.memory = std::span(memory).first(3);
    fails("missing_range",[&]{ plan.step(limited,1,0); });
    fails("invalid_counter_draw",[&]{ plan.step(draw,3,0); });
    scalar[0] = 1;
    if (plan.step(limited,2,0).active) throw std::runtime_error("skipped branch requested a view");
    fails("stale_counter_step",[&]{ plan.recheck(draw,first_step); });
    scalar[0] = 3;
    users[2] = 1023;
    fails("counter_index_bounds",[&]{ plan.step(draw,2,254); });
    users[2] = 1024;
    users[18] = 770;
    fails("counter_index_bounds",[&]{ plan.step(draw,1,0); });
    users[18] = 1536;
    users[0] = 0x8000;
    fails("counter_view_alias",[&]{ plan.step(draw,1,0); });
    users[0] = 0x4000;
    users[2]--;
    fails("stale_counter_step",[&]{ plan.recheck(draw,first_step); });
    users[2]++;
    table[5] = 1u << 24; // shifting this DWORD would wrap back to record zero
    fails("counter_index_bounds",[&]{ plan.step(draw,2,0); });
    table[5] = 1;
    table[4] = 1;
    fails("stale_counter_step",[&]{ plan.recheck(draw,first_step); });
    table[4] = 0;
    records[768*4]++;
    fails("stale_counter_step",[&]{ plan.recheck(draw,first_step); });
    records[768*4]--;
    packed[2]--;
    fails("stale_counter_step",[&]{ plan.recheck(draw,first_step); });
    packed[2]++;
    plan.recheck(draw,first_step);

    auto single = body;
    single[4] = 1; // mixed zero/one lanes still require conditional views
    verify(single,true);
    for (Word count : {1u,255u}) {
        auto uniform = body;
        uniform.insert(uniform.begin()+3,{0x7e0a02ff,count});
        verify(uniform,true);
    }
    auto zero = body;
    zero[4] = 0;
    // Give the overwritten index a live incoming value, then consume it
    // and SCC after restoration. Neither loop descriptor has a valid view.
    zero.insert(zero.begin()+5,0x7e400287); // v32 = 7
    zero.insert(zero.end(),{0x85068182,0x7e0a0320});
    auto code = fixture(16,7);
    code.insert(code.begin()+14,zero.begin(),zero.end());
    const auto skipped = archive_graphics::vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
    if (!skipped.buffers.empty() || skipped.reads.size() != 1 || skipped.reads[0].sgpr != 4 ||
        !skipped.source.contains("(0u == 0u) ? 2u : 1u") || !skipped.source.contains(" = r1;"))
        throw std::runtime_error("empty counter loop changed bindings or incoming state");
    auto stale_zero = zero;
    stale_zero.insert(stale_zero.begin()+5,0x7e640281);
    verify(stale_zero,false);
    auto pending = zero;
    pending.insert(pending.begin()+5,{0xe0002000,0x80061f05}); // outstanding v31
    pending.push_back(0x7e0a031f);
    verify(pending,false); // skipped waits cannot retire the earlier read
    pending.insert(pending.end()-1,0xbf8c3f70);
    auto drained = fixture(16,7);
    drained.insert(drained.begin()+14,pending.begin(),pending.end());
    (void)translate(drained);
    auto change = [&](size_t pos, Word mask) {
        auto bad = body;
        bad[pos] ^= mask;
        verify(bad,false);
    };
    change(4,256);                       // wider bound
    change(2,0x100);                     // multiplier still pending
    change(seed,1);                      // nonzero seed
    change(seed+6,3);                    // wrong step
    change(seed+3,1);                    // exit skips restore
    change(first+1,1);                   // wrong index
    change(first+3,1u << 16);            // different descriptor
    change(first+6,3);                   // weight still pending
    change(first+8,1);                   // adjacent element pending
    change(first+10,1);                  // changed shift source
    change(second+5,1u << 16);
    change(second+6,1);                  // first XYZW still pending
    change(second+7,(64u ^ 50u) << 17);  // clobber bound
    change(edge-1,1);                    // duplicate component
    change(edge,1);                       // back edge misses CMPX
    change(edge+1,2);
    for (Word stale : {0x7e640280u,0xbe880381u}) {
        auto bad = body;
        bad.insert(bad.begin()+5,stale); // replaced bound or descriptor
        verify(bad,false);
    }
}

int main() try {
    counter_loop();
    vertex_typed_bytes();
    vertex_pc();
    vertex_descriptor_pressure();
    vcc_field_reads();
    vcc_paired_reads();
    vcc_target_read();
    conditional_scalar_read();
    scalar_sdwa_min();
    scalar_sdwa_ashr();
    parameter_exports();
    volume_sample();
    formatted_relative();
    formatted_relative_loop();
    selected_relative_loop();
    formatted_offsets();
    scheduled_descriptor();
    descriptor_lifetimes();
    indexed_descriptor_select();
    spill_descriptors();
    {
        auto code = fixture(20,3);
        code.resize(14);
        code.insert(code.end(), {0xea692000,0x80030c05,0xbf8c3f70,
                                 0xf80008cf,0x0d0c0d0c,0xbf810000});
        if (!translate(code).contains("id < shape0.y ? data0[id * shape0.x + 1u] : 0u"))
            throw std::runtime_error("incorrect typed XY index");
        for (Word op : {0xea011000u,0xea011030u}) {
            code[14] = op;
            try { (void)translate(code); }
            catch (const std::runtime_error& e) {
                if (std::string_view(e.what()) == "unproven typed buffer byte offset at byte 56") continue;
                throw;
            }
            throw std::runtime_error("accepted offset-only typed XY");
        }
    }
    auto code = fixture(9, 7);
    auto src = translate(code);
    auto delayed = code;
    delayed.insert(delayed.begin(), {0xbf80000f, 0x7e000000});
    if (translate(delayed) != src) throw std::runtime_error("NOP changed vertex output");
    reject(delayed, 0, 16); // reserved wait count
    reject(delayed, 1, 1);  // noncanonical V_NOP
    auto left = code;
    left[15] = 0x340e0a82; // v7 = v5 << 2
    if (!translate(left).contains("id << (2u & 31u)"))
        throw std::runtime_error("vertex shift mismatch");
    if (src != translate(fixture(14, 7)) || src == translate(fixture(9, 3)) ||
        !src.contains("7u & id") || !src.contains("id >> (3u & 31u)") ||
        !src.contains("as_type<float>(1073741824u) * as_type<float>(r2)") ||
        !src.contains("float4(as_type<float>(r5), as_type<float>(r3), as_type<float>(r2), as_type<float>(r4))"))
        throw std::runtime_error("vertex routing mismatch");
    Code signed_code = code;
    signed_code.resize(16);
    signed_code.push_back(0xd7460000 | 9);
    signed_code.push_back(264u | (131u << 9) | (193u << 18)); // (instance << 3) - 1
    signed_code.push_back(0x7e000a00 | (9u << 17) | 265u);
    signed_code.push_back(0x7e000200 | (8u << 17) | 242u);
    signed_code.insert(signed_code.end(), code.end()-3, code.end());
    auto shifted = translate(signed_code);
    if (!shifted.contains("inst [[instance_id]]") ||
        !shifted.contains("(inst << (3u & 31u)) + 4294967295u") ||
        !shifted.contains("float(as_type<int>(r2))"))
        throw std::runtime_error("signed shift-add mismatch");
    reject(signed_code, 16, 1u << 8); // ABS
    reject(signed_code, 16, 1u << 11); // OP_SEL
    reject(signed_code, 17, 1u << 27); // OMOD
    reject(signed_code, 17, 1u << 29); // NEG
    auto decode = [](const Code& words) {
        return archive_graphics::vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(words));
    };
    // Select EXEC or zero into s20:21 from a constant comparison, then
    // branch to the exact restore. Observe the scalar result after the join.
    auto guarded = [](const Code& body) {
        auto words = fixture(16, 7);
        words.insert(words.begin()+14, body.begin(), body.end());
        return words;
    };
    auto reject_at = [](const Code& words, unsigned index) {
        try {
            (void)translate(words);
        } catch (const std::runtime_error& e) {
            const auto location = "at byte " + std::to_string(4*index);
            const std::string_view message = e.what();
            if (message.contains(location + " ") || message.ends_with(location)) return;
            throw;
        }
        throw std::runtime_error("accepted unsafe guarded scalar operation");
    };
    constexpr Word full = 0xbf068080, empty = 0xbf068180, select_exec = 0x8594807e;
    constexpr Word save = 0xbe982414, restore = 0xbefe0418, execz = 0xbf880000;
    constexpr Word load = 0xf4240000 | (4u << 6) | 6u, offset = 0xfa000000;
    constexpr Word wait = 0xbf8cc07f, move = 0xbe860305, consume = 0x7e0a0206;
    // Snapshot v9 in POS0, then replace it for PARAM0. Both VCC words
    // are complete scalars here, including the aliased OR destination.
    constexpr Word lo = 0x876a8385, hi = 0x876bff86, combine = 0x886a6a6b;
    auto after_position = [&](const Code& body) {
        auto words = code;
        words.insert(words.end()-1,body.begin(),body.end());
        return words;
    };
    auto position_first = [&] {
        auto first = code;
        std::rotate(first.begin()+7,first.begin()+12,first.end()-1);
        std::rotate(first.end()-6,first.end()-2,first.end()-1);
        return first;
    };
    // PARAM0 and POS0 use old v9. XY reads its index from the same
    // register it replaces with Y, then PARAM1 consumes both new words.
    constexpr Word xy = 0xe0042004, args = 0x80030809, vmwait = 0xbf8c3f70;
    auto indexed = after_position({0xf8000203,0x0709,xy,args,vmwait,0xf8000213,0x0908});
    auto xy_stage = archive_graphics::vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(indexed));
    const auto& source = xy_stage.source;
    if (xy_stage.buffers.size() != 1 || xy_stage.buffers[0].formatted_words != 2 ||
        xy_stage.buffers[0].extent != 12 || xy_stage.buffers[0].formatted_offset != 4 ||
        !source.contains("word100_0 = r5 < shape0.y ? data0[r5 * shape0.x + 1u] : 0u;") ||
        !source.contains("word100_1 = r5 < shape0.y ? data0[r5 * shape0.x + 2u] : 0u;") ||
        !source.contains("ArchiveVertexOut{float4(as_type<float>(r5), as_type<float>(r3)") ||
        !source.contains("float4(as_type<float>(r5), as_type<float>(r3), 0.0f, 0.0f), "
                         "float4(as_type<float>(word100_0), as_type<float>(word100_1)"))
        throw std::runtime_error("post-position XY routing mismatch");
    {
        using namespace archive_graphics;
        using namespace ps5::gpu;
        const auto& request = xy_stage.buffers.front();
        std::array<Word,8> users{0,0,0,0,0x2000,20u << 16,2,0x4dfac};
        std::array<uint8_t,40> bytes{};
        bytes[24] = 37;
        bytes[28] = 91;
        const Snapshot memory[]{{0x2000,bytes}};
        auto view = [&] {
            auto desc = descriptor<4>(request.descriptor,xy_stage.reads,{},users);
            return indexed_view(request,desc,memory);
        };
        auto data = view();
        if (data.bytes.size() != 40 || data.stride != 20 || data.bytes[data.stride+4] != 37 || data.bytes[data.stride+8] != 91)
            throw std::runtime_error("wrong XY descriptor or stride");
        for (auto stride : {0u,12u,24u}) { // missing, truncated format, short backing
            users[5] = stride << 16;
            try { (void)view(); }
            catch (const Error&) { continue; }
            throw std::runtime_error("accepted unproven XY bounds");
        }
    }
    auto incomplete = position_first();
    incomplete.insert(incomplete.begin()+18,{xy,args,vmwait});
    reject_at(incomplete,18);
    reject_at(after_position({xy,args,0xbf8cff0f,0xf8000203,0x0908}),26); // export wait
    reject_at(after_position({xy,args,vmwait+1,0xf8000203,0x0809}),26); // partial wait
    reject_at(after_position({xy,args,xy,0x80030705}),25); // overlapping destination
    reject_at(after_position({xy,args,xy,0x80030a09}),25); // pending index
    reject_at(after_position({xy,args ^ 0x40000000}),23); // unknown scalar offset
    reject_at(after_position({xy,args ^ 0x40}),23); // unwritten index
    reject_at(after_position({xy+1,args}),23); // unaligned
    reject_at(after_position({xy+0x40000,args}),23); // XYZ
    auto params = after_position({lo,hi,0x80000004,combine,0x7e12026a,0x7e0e026b,
                                  0xf8000203,0x00000709});
    auto output = translate(params);
    const auto begin = output.find("uint r6 = ");
    unsigned x,y,z,w;
    int end = 0;
    if (begin == std::string::npos ||
        std::sscanf(output.c_str()+begin,"uint r6 = %uu & %uu; uint r7 = %uu & %uu; "
                    "uint r8 = r7 | r6;%n",&x,&y,&z,&w,&end) != 4 || !end ||
        ((z & w) | (x & y)) != 5 || (z & w) != 4 || !output.contains("r9 = r8;") ||
        !output.contains("r10 = r7;") ||
        !output.contains("ArchiveVertexOut{float4(as_type<float>(r5), as_type<float>(r3)") ||
        !output.contains("), float4(as_type<float>(r9), as_type<float>(r10), 0.0f, 0.0f)"))
        throw std::runtime_error("post-position scalar routing mismatch");
    for (Word op : {lo,combine}) {
        auto first = position_first();
        first.insert(first.begin()+9,{lo,hi,4});
        (void)translate(first);
        first.insert(first.begin()+21,op);
        reject_at(first,21); // position first, connectivity still owed
        auto flags = translate(guarded({lo,hi,4,op,0x85068182}));
        if (!flags.contains("(r2 != 0u) ? 2u : 1u"))
            throw std::runtime_error("scalar logic SCC mismatch");
    }
    // SOP2 opcode 0x24. Construct the reference one bit at a time so
    // truncation at bit 31 is independent of the translator's shifts.
    auto bfm = [](Word dst, Word width, Word start) {
        return 0x92000000u | (dst << 16) | ((128u + start) << 8) | (128u + width);
    };
    for (Word dst : {6u,107u}) for (auto [width,start] : {std::pair{0u,7u}, {1u,31u}, {31u,0u}, {32u,1u},
                               {33u,32u}, {8u,23u}, {12u,29u}, {31u,63u}}) {
        Word expected = 0;
        for (unsigned bit = start % 32; bit < 32 && bit < start % 32 + width % 32; ++bit)
            expected |= 1u << bit;
        const auto out = translate(after_position({
            0xf8000203,0x0709,bfm(dst,width,start),0x7e120200 | dst,0xf8000213,0x0709}));
        if (!out.contains("uint r6 = " + std::to_string(expected) + "u;") ||
            !out.contains("ArchiveVertexOut{float4(as_type<float>(r5), as_type<float>(r3)") ||
            !out.contains("float4(as_type<float>(r5), as_type<float>(r3), 0.0f, 0.0f), "
                          "float4(as_type<float>(r6), as_type<float>(r3)"))
            throw std::runtime_error("incorrect BFM mask or changed prior export");
    }
    {
        const Word mask = bfm(6,3,2);
        const auto flags = translate(guarded({full,mask,0x85068182}));
        if (!flags.contains("(0u == 0u) ? 2u : 1u"))
            throw std::runtime_error("BFM changed SCC");
        reject_at(guarded({mask,0x85068182}),15); // no SCC producer
        auto first = position_first();
        first.insert(first.begin()+18,mask);
        reject_at(first,18); // connectivity still owed
        reject_at(guarded({full,select_exec,save,execz|1,mask,restore}),18);
        for (Word bad : {bfm(106,3,2),bfm(126,3,2),
                         0x92068206u,0x92060683u,0x920682f0u})
            reject_at(after_position({mask,bad}),24);
        reject_at(after_position({0x920682ff,3}),23); // literal width
        reject_at(after_position({0x9206ff83,2}),23); // literal offset
        for (Word dst : {4u,5u})
            reject_at(after_position({load,offset,bfm(dst,3,2),wait}),25);
        reject_at(after_position({load,offset,mask,0x7e120204,wait}),26);
        reject_at(after_position({load,offset,mask}),27);
        auto reuse = translate(after_position({load,offset,mask,wait,bfm(4,1,3),
                                               0x7e120204,0x7e0e0206,0xf8000203,0x0709}));
        if (!reuse.contains("r6 = 8u;") || !reuse.contains("r7 = 28u;"))
            throw std::runtime_error("BFM lost independent word or reused stale load");
    }
    {
        // Replace one retired descriptor word, issue XY, then reuse the
        // register. Binding must see the mask at issue, not either neighbor.
        auto program = fixture(20,7);
        program.insert(program.end()-1,{0xf4080304,offset,wait,bfm(15,3,2),
                                        xy,args,bfm(15,1,3),vmwait});
        const auto stage = decode(program);
        std::array<Word,4> table{0x2345,20u << 16,2,0x4dfac};
        const std::array<Word,2> users{0x1000,0};
        const ps5::gpu::Snapshot memory[]{{0x1000,{reinterpret_cast<const uint8_t*>(table.data()),sizeof(table)}}};
        const auto bound = archive_graphics::bind(stage.reads,users,memory);
        auto actual = archive_graphics::descriptor<4>(stage.buffers.at(0).descriptor,stage.reads,bound,users);
        table[3] = 28;
        if (actual != table) throw std::runtime_error("wrong BFM descriptor provenance");
        reject_at(after_position({bfm(15,3,2),xy,args,vmwait}),24); // incomplete descriptor
    }
    constexpr Word seed = 0x8804ff80, extract = 0x9384ff04, to_lo = 0x93eaff04;
    constexpr Word field = (7u << 16) | 7u, pair_bits = (2u << 16) | 5u, shift = 0x8f6b846a;
    // In-place s4 extraction, replacement of VCC low, then replacement of
    // high. PARAM0 must retain both original words after PARAM1 is built.
    auto routed = translate(after_position({
        lo,hi,4,0x7e12026a,0x7e0e026b,0xf8000203,0x0709,
        seed,0x3f60,extract,field,to_lo,pair_bits,shift,
        0x7e12026a,0x7e0e026b,0xf8000213,0x0709}));
    auto start = routed.find("uint r10 = ");
    unsigned input, off, mask, off2, mask2, count;
    end = 0;
    if (start == std::string::npos ||
        std::sscanf(routed.c_str()+start,"uint r10 = 0u | %uu; uint r11 = (r10 >> %uu) & %uu; "
                    "uint r12 = (r11 >> %uu) & %uu; uint r13 = r12 << (%uu & 31u);%n",
                    &input,&off,&mask,&off2,&mask2,&count,&end) != 6 || !end ||
        off != 7 || mask != 127 || off2 != 5 || mask2 != 3 || count != 4 ||
        ((input >> off) & mask) != 126 || ((((input >> off) & mask) >> off2) & mask2) << count != 48 ||
        !routed.contains("r8 = r6;") || !routed.contains("r9 = r7;") ||
        !routed.contains("r14 = r12;") || !routed.contains("r15 = r13;") ||
        !routed.contains("ArchiveVertexOut{float4(as_type<float>(r5), as_type<float>(r3)") ||
        !routed.contains("float4(as_type<float>(r8), as_type<float>(r9), 0.0f, 0.0f), "
                         "float4(as_type<float>(r14), as_type<float>(r15)"))
        throw std::runtime_error("post-position scalar extraction or shift mismatch");
    // A scalar-to-low shift followed by an in-place shift uses the
    // previous low word and a masked count. High must survive both.
    auto alias_shift = translate(after_position({hi,4,seed,3,0x8f6a8104,0x8f6aa16a,
                                                0x7e12026a,0x7e0e026b,0xf8000203,0x0709}));
    if (!alias_shift.contains("r7 = 0u | 3u;") ||
        !alias_shift.contains("r8 = r7 << (1u & 31u);") ||
        !alias_shift.contains("r9 = r8 << (33u & 31u);") ||
        !alias_shift.contains("r10 = r9;") || !alias_shift.contains("r11 = r6;"))
        throw std::runtime_error("aliased VCC shift mismatch");
    auto high_shift = translate(after_position({lo,hi,4,0x8f6b826b,0x7e12026a,0x7e0e026b,
                                               0xf8000203,0x0709}));
    if (!high_shift.contains("r8 = r7 << (2u & 31u);") ||
        !high_shift.contains("r9 = r6;") || !high_shift.contains("r10 = r8;"))
        throw std::runtime_error("aliased high shift changed low word");
    reject_at(after_position({load,offset,0x8f6a8104,wait}),25);
    for (Code op : {Code{extract,field},Code{shift}}) {
        auto first = position_first();
        first.insert(first.begin()+9,{seed,0x3f60,lo});
        first.insert(first.begin()+21,op.begin(),op.end());
        reject_at(first,21);
        // CSELECT consumes the same SCC expression in the body.
        Code flags{seed,0x3f60,lo};
        flags.insert(flags.end(),op.begin(),op.end());
        flags.push_back(0x85068182);
        if (!translate(guarded(flags)).contains("(r2 != 0u) ? 2u : 1u"))
            throw std::runtime_error("extract/shift SCC mismatch");
        Code arm{seed,0x3f60,lo,full,select_exec,save,execz | Word(op.size())};
        arm.insert(arm.end(),op.begin(),op.end());
        arm.push_back(restore);
        reject_at(guarded(arm),21);
    }
    for (Word bad : {0u,33u << 16,field | 32u,field | 0x80000000u,(32u << 16) | 1u})
        reject_at(after_position({seed,1,extract,bad}),25);
    reject_at(after_position({load,offset,to_lo,field,wait}),25); // pending source
    reject_at(after_position({load,offset,0x9384ff81,field,wait}),25); // pending destination
    reject_at(after_position({shift}),23); // undefined VCC low
    reject_at(after_position({lo,0x8f6b046a}),24); // register count
    reject_at(after_position({0x8f048281}),23); // unrelated shift
    reject_at(after_position({lo,combine}),24); // missing high word
    reject_at(after_position({hi,4,combine}),25); // missing low word
    reject_at(after_position({0x7d840a83,lo,combine}),25); // lane mask has no scalar high word
    reject_at(after_position({load,offset,0x87068304,wait}),25); // pending source
    reject_at(after_position({load,offset,0x88048381,wait}),25); // pending destination
    (void)translate(after_position({load,offset,lo,wait,0x88046a04}));
    reject_at(after_position({load,offset,lo}),27); // independent logic cannot retire a load
    constexpr Word load_lo = 0xf4200000 | (106u << 6) | 6u;
    // v5 = min(s4, VCC_LO). Require the failure at the consumer itself.
    constexpr Word vmin_lo = 0x1e0ad4f9, min_s4 = 0x86860604, set4 = 0xbe840381;
    const auto retired_min = translate(guarded({set4,load_lo,offset,wait,vmin_lo,min_s4}));
    if (!retired_min.contains("7u & r0") || !retired_min.contains(
            "r0 = as_type<uint>(fmin(as_type<float>(1u), as_type<float>(b4[0])))"))
        throw std::runtime_error("incorrect retired VCC minimum");
    reject_at(guarded({set4,0xbeea0381,load_lo,offset,vmin_lo,min_s4,wait}),18);
    reject_at(guarded({set4,load_lo,offset,wait | 0x100,vmin_lo,min_s4,wait}),18);
    reject_at(guarded({set4,0xbeea0381,0x7d840a83,0xbeeb0381,vmin_lo,min_s4}),18);
    reject_at(guarded({set4,0xbeea0381,full,0xbf840002,0xbeea03ff,2,vmin_lo,min_s4}),20);
    constexpr Word init_lo = 0x886aff80, equal_lo = 0xbf066a80, add_lo = 0x98eaff6a;
    // Observe the shift-add carry and VCC equality in the body.
    struct CarryCase { Word input, addend, result; bool equal, carry; };
    for (auto t : {CarryCase{0,7,7,true,false},
                   CarryCase{0x10000001,3,19,false,true}, // shift alone
                   CarryCase{0x0fffffff,16,0,false,true}, // addition alone
                   CarryCase{0xffffffff,17,1,false,true}}) {
        auto flags = translate(guarded({init_lo,t.input,equal_lo,0x85068182,
                                        add_lo,t.addend,0x85068182}));
        auto begin_flags = flags.find("uint r0 = ");
        unsigned low, literal;
        int consumed = 0;
        if (begin_flags == std::string::npos ||
            std::sscanf(flags.c_str()+begin_flags,
                        "uint r0 = 0u | %uu; uint r1 = (0u == r0) ? 2u : 1u; "
                        "uint r2 = r0 << 4u; uint r3 = r2 + %uu; "
                        "uint r4 = (((r0 >> 28u) != 0u || r3 < r2)) ? 2u : 1u;%n",
                        &low,&literal,&consumed) != 2 || !consumed)
            throw std::runtime_error("wrong VCC equality or shift-add SCC operands");
        const Word scaled = low << 4, sum = scaled + literal;
        const auto wide = std::uint64_t(t.input) * 16 + t.addend;
        if ((low == 0) != t.equal || sum != t.result || sum != Word(wide) ||
            ((low >> 28) != 0 || sum < scaled) != t.carry || (wide > 0xffffffffu) != t.carry)
            throw std::runtime_error("wrong VCC result or carry");

        auto exports = translate(after_position({
            init_lo,t.input,hi,4,0x7e12026a,0x7e0e026b,0xf8000203,0x0709,
            equal_lo,add_lo,t.addend,0x7e12026a,0x7e0e026b,0xf8000213,0x0709}));
        if (!exports.contains("r6 = 0u | " + std::to_string(low) + "u;") ||
            !exports.contains("r7 = 6u & 4u;") ||
            !exports.contains("r8 = r6;") || !exports.contains("r9 = r7;") ||
            !exports.contains("r10 = r6 << 4u;") ||
            !exports.contains("r11 = r10 + " + std::to_string(literal) + "u;") ||
            !exports.contains("r12 = r11;") || !exports.contains("r13 = r7;") ||
            !exports.contains("ArchiveVertexOut{float4(as_type<float>(r5), as_type<float>(r3)") ||
            !exports.contains("float4(as_type<float>(r8), as_type<float>(r9), 0.0f, 0.0f), "
                              "float4(as_type<float>(r12), as_type<float>(r13)"))
            throw std::runtime_error("VCC shift-add changed previous exports or high word");
    }
    for (Code op : {Code{equal_lo},Code{add_lo,7}}) {
        auto first = position_first();
        first.insert(first.begin()+9,lo);
        first.insert(first.begin()+19,op.begin(),op.end());
        reject_at(first,19); // connectivity still owed
        Code arm{lo,full,select_exec,save,execz | Word(op.size())};
        arm.insert(arm.end(),op.begin(),op.end());
        arm.push_back(restore);
        reject_at(guarded(arm),19);
        reject_at(after_position(op),23);
        Code mask_only{lo,0x7d840a83};
        mask_only.insert(mask_only.end(),op.begin(),op.end());
        reject_at(after_position(mask_only),25);
        Code pending_lo{lo,load_lo,offset};
        pending_lo.insert(pending_lo.end(),op.begin(),op.end());
        pending_lo.push_back(wait);
        reject_at(after_position(pending_lo),26);
        pending_lo.insert(pending_lo.begin()+3,wait);
        pending_lo.pop_back();
        (void)translate(after_position(pending_lo));
    }
    reject_at(after_position({lo,0xbf076a80}),24); // inequality
    reject_at(after_position({hi,4,0xbf066b80}),25); // high comparison
    reject_at(after_position({lo,0x98ebff6a,7}),24); // different destination
    reject_at(after_position({lo,0x98ea816a}),24); // inline addend
    reject_at(after_position({lo,equal_lo,0x85068182}),25); // unverified consumer
    // Select EXEC or zero into s4:5. The predicate snapshots SCC even
    // when the next scalar instruction changes both SCC and VCC low.
    constexpr Word exec4 = 0x8584807e, choose9 = 0xd5010009;
    constexpr Word args4 = 261u | (264u << 9) | (4u << 18);
    {
        // Save PARAM0, then replace v7 with rsqrt(v8) and select it or
        // the vertex id using s4:5 after VCC and SCC have been reused.
        constexpr Word rsq = 0x7e0e5d08, pick7 = 261u | (263u << 9) | (4u << 18);
        for (Word input : {0u,0x80000000u}) {
            const auto text = translate(after_position({0xf8000203,0x0709,init_lo,input,
                equal_lo,rsq,exec4,lo,choose9,pick7,0xf8000213,0x0709}));
            unsigned lhs, rhs, bits;
            const auto source = text.find("uint r4 = ");
            const auto at = text.find("uint r6 = ");
            if (source == std::string::npos || at == std::string::npos ||
                std::sscanf(text.c_str()+source,"uint r4 = %uu;", &bits) != 1 ||
                std::sscanf(text.c_str()+at,"uint r6 = %uu | %uu;", &lhs,&rhs) != 2 ||
                (lhs | rhs) != input ||
                !text.contains("r7 = as_type<uint>(rsqrt(as_type<float>(r4)));") ||
                !text.contains("r9 = (0u == r6) ? r7 : id;") ||
                !text.contains("ArchiveVertexOut{float4(as_type<float>(r5), as_type<float>(r3)") ||
                !text.contains("float4(as_type<float>(r5), as_type<float>(r3), 0.0f, 0.0f), "
                               "float4(as_type<float>(r9), as_type<float>(r7)"))
                throw std::runtime_error("wrong reciprocal square root, predicate or saved export");
            const Word mask = (lhs | rhs) == 0 ? ~0u : 0u;
            const Word root = std::bit_cast<Word>(1.0f / std::sqrt(std::bit_cast<float>(bits)));
            if (((root & mask) | (13u & ~mask)) != (input ? 13u : 0x3f800000u))
                throw std::runtime_error("wrong EXEC selection across reciprocal square root");
        }
        reject_at(after_position({rsq,exec4}),24);
        reject_at(after_position({lo,equal_lo,0x88068080,rsq,exec4}),27);
        reject_at(after_position({lo,equal_lo,0x7e0e5c6a,exec4}),26); // scalar source
        reject_at(after_position({lo,equal_lo,0x7e0e6708,exec4}),26); // sqrt
        reject(after_position({lo,equal_lo,0x7e0e5cf9,0x00260608,exec4}),25,0); // SDWA ABS
        for (Word change : {1u,0x100u,0x10000u})
            reject_at(after_position({lo,equal_lo,rsq,exec4 ^ change}),26);
        for (Word half : {4u,5u})
            reject_at(after_position({lo,equal_lo,rsq,exec4,0x88008180 | (half << 16),
                                      choose9,pick7}),28);
        reject_at(after_position({load,offset,lo,equal_lo,rsq,exec4,wait}),28);
        reject_at(after_position({load_lo,offset,equal_lo,rsq,exec4,wait}),25);
        (void)translate(after_position({load_lo,offset,wait,equal_lo,rsq,exec4}));
        reject_at(after_position({xy,args,lo,equal_lo,rsq,exec4,vmwait}),27);
        reject_at(after_position({xy,args,lo,equal_lo,0x7e105d07,exec4,vmwait}),27); // pending dst
        reject_at(after_position({xy,args,0xbf8cff0f,lo,equal_lo,rsq,exec4,vmwait}),28);
        (void)translate(after_position({xy,args,vmwait,lo,equal_lo,rsq,exec4}));
    }
    {
        constexpr Word exec_vcc = 0x85ea807e, args_vcc = 261u | (264u << 9) | (106u << 18);
        const Word high = bfm(107,3,2);
        // Compare the independent low word. BFM writes a nonzero mask
        // regardless of SCC, then a fresh pair replaces both scalar words.
        for (Word input : {0u,1u}) {
            const auto text = translate(after_position({init_lo,input,equal_lo,high,
                0x7e0e026a,0x7e12026b,exec_vcc,0xf8000203,0x0709,choose9,args_vcc,
                0xf8000213,0x0709}));
            unsigned lhs, rhs;
            const auto at = text.find("uint r6 = ");
            if (at == std::string::npos ||
                std::sscanf(text.c_str()+at,"uint r6 = %uu | %uu;", &lhs,&rhs) != 2 ||
                (lhs | rhs) != input || ((lhs | rhs) == 0 ? 13u : 1u) != (input ? 1u : 13u) ||
                !text.contains("r7 = r6;") || !text.contains("r8 = 28u;") ||
                !text.contains("r9 = (0u == r6) ? r4 : id;") ||
                !text.contains("float4(as_type<float>(r8), as_type<float>(r7), 0.0f, 0.0f), "
                               "float4(as_type<float>(r9), as_type<float>(r7)"))
                throw std::runtime_error("BFM changed VCC low, SCC or saved parameters");
        }
        reject_at(after_position({lo,equal_lo,exec_vcc,high,choose9,args_vcc}),27);
        reject_at(after_position({lo,equal_lo,exec_vcc,high,0x7e12026a}),27);
        reject_at(after_position({lo,high,choose9,args_vcc}),25);
        reject_at(after_position({high,exec_vcc}),24);
        auto first = position_first();
        first.insert(first.begin()+18,high);
        reject_at(first,18);
        reject_at(guarded({full,select_exec,save,execz|1,high,restore}),18);
        for (Word bad : {0x926b8206u,0x926b0683u,0x926b82f0u,0x926bff83u,0x926b82ffu})
            reject_at(after_position({bad,0xbf800000}),23);
        constexpr Word load_hi = load_lo + 64, load_pair = 0xf4241a86;
        for (Word op : {load_hi,load_pair}) {
            reject_at(after_position({op,offset,high,wait}),25);
            (void)translate(after_position({op,offset,wait,high,0x7e12026b}));
        }
        reject_at(after_position({load_lo,offset,high,0x7e12026a,wait}),26);
        (void)translate(after_position({load_lo,offset,high,wait,0x7e12026a}));
        // Snapshot both the descriptor and VCC offset at issue.
        const auto stage = decode(after_position({bfm(107,1,2),0xe0082004,0x6b030809,
                                                 high,bfm(15,1,3),vmwait}));
        const auto& req = stage.buffers.at(0);
        const std::array<Word,8> users{0,0,0,0,0x2000,24u << 16,2,0x4dfac};
        if (archive_graphics::resolve_word(req.base_offset,stage.reads,{},users) != 4 ||
            archive_graphics::descriptor<4>(req.descriptor,stage.reads,{},users)[3] != users[7])
            throw std::runtime_error("BFM changed an issued buffer read");
    }
    for (Word input : {0u,1u}) {
        auto text = translate(after_position({init_lo,input,equal_lo,0xbf800000,exec4,lo,
                                              choose9,args4,0xf8000203,0x0709}));
        unsigned lhs, rhs;
        const auto at = text.find("uint r6 = ");
        if (at == std::string::npos || std::sscanf(text.c_str()+at,
                        "uint r6 = %uu | %uu;", &lhs,&rhs) != 2 ||
            !text.contains("r8 = (0u == r6) ? r4 : id;") ||
            !text.contains("ArchiveVertexOut{float4(as_type<float>(r5), as_type<float>(r3)") ||
            !text.contains("), float4(as_type<float>(r8), as_type<float>(r3)") ||
            ((lhs | rhs) == 0 ? 0xffffffffu : 0u) != (input ? 0u : 0xffffffffu))
            throw std::runtime_error("wrong post-position EXEC choice");
    }
    for (Word half : {4u,5u}) {
        reject_at(after_position({seed,1,0x8805ff80,2,lo,equal_lo,exec4,0x7e120200 | half}),30);
        reject_at(after_position({lo,equal_lo,exec4,0x88008180 | (half << 16),choose9,args4}),27);
    }
    reject_at(after_position({exec4}),23);
    reject_at(after_position({lo,equal_lo,lo,exec4}),26);
    reject_at(after_position({lo,equal_lo,exec4 | 0x100}),25);
    reject_at(after_position({lo,equal_lo,exec4 | 0x10000}),25);
    reject_at(after_position({load,offset,lo,equal_lo,exec4,wait}),27);
    (void)translate(after_position({load,offset,wait,lo,equal_lo,exec4}));

    // Both predecessor paths select the original descriptor control on
    // equality, otherwise the old VCC low. Reuse both inputs before XY.
    constexpr Word eq4 = 0xbf068004, select15 = 0x850f6a0f;
    for (bool pair : {false,true}) {
        Code ops{0xf4080304,offset,wait,0x9384ff0e,1u << 16,init_lo,0x1234};
        if (pair)
            ops.insert(ops.end(),{0x93eaff6a,2u << 16,add_lo,12u << 16,0x94ea6a0c});
        else
            ops.insert(ops.end(),{equal_lo,0x8586807e});
        ops.insert(ops.end(),{eq4,select15,seed,0,lo,0x7e12020f,0xf8000203,0x0709,
                              xy,args,vmwait});
        auto program = fixture(20,7);
        program.insert(program.end()-1,ops.begin(),ops.end());
        const auto stage = decode(program);
        const auto& text = stage.source;
        const std::string selected = pair ? "r13" : "r8";
        if (!text.contains(selected + " = (r6 == 0u) ? b0[3] : " + (pair ? "r11;" : "r7;")) ||
            !text.contains(" = " + selected + ";") ||
            !text.contains("ArchiveVertexOut{float4(as_type<float>(r5), as_type<float>(r3)") ||
            !text.contains(pair ? "), float4(as_type<float>(r16)," : "), float4(as_type<float>(r11),"))
            throw std::runtime_error("wrong scalar-first select or exports");
        for (Word count : {2u,3u}) {
            std::array<Word,4> table{0x2345,20u << 16,count,0x4dfac};
            std::array<Word,2> users{0x1000,0};
            const ps5::gpu::Snapshot memory[]{{0x1000,{reinterpret_cast<const uint8_t*>(table.data()),sizeof(table)}}};
            auto bound = archive_graphics::bind(stage.reads,users,memory);
            auto actual = archive_graphics::descriptor<4>(stage.buffers.at(0).descriptor,stage.reads,bound,users);
            if (count == 3) table[3] = pair ? 0x345 : 0x1234;
            if (actual != table) throw std::runtime_error("wrong scalar-first descriptor");
        }
    }
    // s15 selects the descriptor control, s18 supplies the byte offset.
    // Replace both after issue. VADDR aliases Y and the old POS0/PARAM0 X.
    for (Word width : {2u,3u,4u}) {
        using namespace archive_graphics;
        using namespace ps5::gpu;
        const Word op = width == 2 ? xy : width == 3 ? 0xe0082004 : 0xe00c2004;
        const Word operands = 0x12030809;
        auto program = fixture(20,7);
        program.insert(program.end()-1,{
            0xf40c0304,offset,wait,0x886a8010,0xbf068011,select15,
            0xf8000203,0x0709,op,operands,0x880f8080,0x88128080,vmwait,
            0xf8000210u | ((1u << width)-1),0x0b0a0908
        });
        const auto stage = decode(program);
        const auto& req = stage.buffers.at(0);
        if (stage.buffers.size() != 1 || req.formatted_words != width ||
            req.formatted_offset != 4 || req.extent != 4+4*width ||
            !stage.source.contains("ArchiveVertexOut{float4(as_type<float>(r5), as_type<float>(r3)") ||
            !stage.source.contains("float4(as_type<float>(r5), as_type<float>(r3), 0.0f, 0.0f), "
                                   "float4(as_type<float>(word124_0), as_type<float>(word124_1)"))
            throw std::runtime_error("lost post-position export or formatted range");
        for (unsigned j = 0; j < width; ++j) {
            const auto name = "word124_" + std::to_string(j);
            if (!stage.source.contains(name + " = r5 < shape0.y ? data0[r5 * shape0.x + " +
                                       std::to_string(j+1) + "u] : 0u;") ||
                !stage.source.contains("as_type<float>(" + name + ")"))
                throw std::runtime_error("wrong post-position lane");
        }
        std::array<Word,2> users{0x1000,0};
        std::array<Word,8> table{0x2000,24u << 16,2,0,0,0,4};
        std::array<uint8_t,48> data{};
        for (unsigned j = 0; j < width; ++j) data[32+4*j] = 13+j;
        auto view = [&](unsigned bytes) {
            const Snapshot memory[]{{0x1000,{reinterpret_cast<const uint8_t*>(table.data()),sizeof(table)}},
                                    {0x2000,{data.data(),bytes}}};
            auto bound = archive_graphics::bind(stage.reads,users,memory);
            auto desc = descriptor<4>(req.descriptor,stage.reads,bound,users);
            return indexed_view(req,desc,memory,stage.reads,bound,users);
        };
        auto invalid = [&](unsigned bytes = 48) {
            try { (void)view(bytes); }
            catch (const Error&) { return; }
            throw std::runtime_error("accepted invalid post-position view");
        };
        for (Word choice : {0u,1u}) {
            table[5] = choice;
            table[3+choice] = 0x4dfac;
            table[4-choice] = 0x14204;
            auto result = view(48);
            if (result.address != 0x2004 || result.stride != 24 || result.bytes.size() != 44)
                throw std::runtime_error("wrong post-position scalar offset");
            for (unsigned j = 0; j < width; ++j)
                if (result.bytes[result.stride+4+4*j] != 13+j)
                    throw std::runtime_error("wrong post-position record");
            invalid(47);
            for (Word bad : {2u,8u,0xfffffffcu}) {
                table[6] = bad;
                invalid();
            }
            table[6] = 4;
            table[3+choice] = 0x14204;
            invalid();
        }
        if (width == 3) {
            if (!stage.source.contains("as_type<float>(word124_1), as_type<float>(word124_2), 0.0f)") ||
                stage.source.contains("word124_3"))
                throw std::runtime_error("wrong XYZ export width or order");
            // Select s18 or VCC_LO using s19, independently of the
            // descriptor choice in s17. Both selections survive reuse.
            auto selected = program;
            selected.insert(selected.begin()+31,{init_lo,4,0xbf068013,0x85126a12});
            selected[35] = 0xe0082000; // IDXEN, no immediate displacement
            const auto offsets = decode(selected);
            const auto& request = offsets.buffers.at(0);
            for (Word control : {0u,1u}) for (Word choice : {0u,1u}) {
                table[5] = control;
                table[3+control] = 0x4dfac;
                table[4-control] = 0x14204;
                table[6] = 0;
                table[7] = choice;
                const Snapshot memory[]{{0x1000,{reinterpret_cast<const uint8_t*>(table.data()),sizeof(table)}},
                                        {0x2000,data}};
                auto bound = archive_graphics::bind(offsets.reads,users,memory);
                auto desc = descriptor<4>(request.descriptor,offsets.reads,bound,users);
                auto result = indexed_view(request,desc,memory,offsets.reads,bound,users);
                if (request.extent != 12 || result.address != 0x2000+4*choice ||
                    result.bytes[24+8] != (choice ? 14 : 13))
                    throw std::runtime_error("wrong selected XYZ offset or Z word");
            }
            auto stale = selected;
            stale.insert(stale.begin()+35,{lo,equal_lo,0x8592807e}); // mask replaces s18:19
            reject_at(stale,38);
            auto first = position_first();
            first.insert(first.begin()+18,{op,0x08030809,vmwait});
            reject_at(first,18);
            reject(program,31,0x2000); // missing IDXEN
            reject(program,31,1); // unaligned immediate
            reject(program,32,1u << 23); // TFE
            auto early = program;
            early[35] = 0xbf8cff0f;
            reject_at(early,36); // export wait leaves XYZ outstanding
            early.erase(early.begin()+35);
            reject_at(early,35);
            auto alias = program;
            alias.insert(alias.begin()+33,{op,0x12030b0a}); // pending Z as index
            reject_at(alias,33);
        }
        // Snapshot PARAM1 before using the selected mask to overwrite Y.
        constexpr Word exp_wait = 0xbf8cff0f;
        for (bool drain : {false,true}) for (Word input : {0u,0x80000000u}) {
            auto scheduled = program;
            scheduled.insert(scheduled.begin()+31,{init_lo,input,equal_lo});
            if (drain) scheduled.insert(scheduled.begin()+34,exp_wait);
            const unsigned read_index = 34 + drain;
            scheduled.insert(scheduled.begin()+read_index+2,exec4);
            scheduled.insert(scheduled.end()-1,{choose9,args4,0xf8000223,0x0709});
            const auto result = decode(scheduled);
            const auto& text = result.source;
            const auto word = "word" + std::to_string(4*read_index);
            const auto& view = result.buffers.at(0);
            if (result.buffers.size() != 1 || view.descriptor != req.descriptor ||
                view.base_offset != req.base_offset || view.formatted_words != width ||
                !text.contains("ArchiveVertexOut{float4(as_type<float>(r5), as_type<float>(r3)") ||
                !text.contains("float4(as_type<float>(r5), as_type<float>(r3), 0.0f, 0.0f), "
                               "float4(as_type<float>(" + word + "_0), as_type<float>(" + word + "_1)") ||
                !text.contains("float4(as_type<float>(r11), as_type<float>(r3)"))
                throw std::runtime_error("scheduled select changed descriptor or exports");

            // Evaluate the emitted condition independently. Only active
            // invocations choose X on equality, otherwise they keep id.
            unsigned lhs, rhs;
            const auto at = text.find("uint r8 = ");
            if (at == std::string::npos ||
                std::sscanf(text.c_str()+at,"uint r8 = %uu | %uu;", &lhs,&rhs) != 2 ||
                !text.contains("r11 = (0u == r8) ? " + word + "_0 : id;") ||
                (lhs | rhs) != input || ((lhs | rhs) == 0 ? data[32] : 1u) != (input ? 1u : 13u))
                throw std::runtime_error("wrong scheduled EXEC choice");

            auto stale = scheduled;
            stale.insert(stale.begin()+read_index,0x88068080); // clobber SCC only, keep VCC
            reject_at(stale,read_index+3);
            reject(scheduled,read_index+2,1); // EXEC high alone
            reject(scheduled,read_index+2,1u << 16); // unaligned pair
            reject(scheduled,read_index+2,1u << 8); // nonzero alternative
            reject(scheduled,read_index+1,(18u ^ 7u) << 24); // undefined offset
            reject(scheduled,read_index+5,1); // VM still pending
            auto early = scheduled;
            early[read_index+5] = exp_wait;
            reject_at(early,read_index+6); // export wait cannot retire VMEM
            auto pending = scheduled;
            pending.insert(pending.begin()+31,{0xf4040104,offset});
            reject_at(pending,read_index+4); // s4:5 still outstanding
        }
        reject(program,25,1u << 8); // pending scalar table
        reject(program,31,0x1000); // additional vector offset
        reject(program,32,(18u ^ 7u) << 24); // undefined offset
        reject(program,32,(18u ^ 106u) << 24); // VCC
        reject(program,35,1); // VM still pending
        for (Word dst : {12u,18u}) {
            auto pending = program;
            pending.insert(pending.begin()+31,{0xf4040004u | (dst << 6),offset});
            reject_at(pending,33); // descriptor or offset replaced by an outstanding scalar read
        }
        auto arm = program;
        arm.insert(arm.begin()+31,{0xbe98247e,execz | 3});
        arm.insert(arm.begin()+35,{vmwait,restore});
        reject_at(arm,31); // no new EXEC guard after POS0
        program.insert(program.begin()+33,{op,operands ^ 12u}); // ready v5, pending VDATA
        reject_at(program,33);
    }
    constexpr Word select5 = 0x85056a05, seed5 = 0x8805ff80;
    {
        // PARAM0 captures v9 before the inline move. Reuse the condition,
        // VCC and selected control after issuing XY from the saved descriptor.
        constexpr Word clear9 = 0x7e120280, eq17 = 0xbf068011;
        auto program = fixture(20,7);
        program.insert(program.end()-1,{
            0xf40c0304,offset,wait,0x886a8010,0xf8000203,0x0709,
            eq17,clear9,select15,xy,args,0x88118080,lo,0x880f8080,vmwait,
            0xf8000213,0x0709
        });
        const auto stage = decode(program);
        const auto& text = stage.source;
        if (stage.buffers.size() != 1 || !text.contains("r6 = b0[4] | 0u;") ||
            !text.contains("r7 = 0u;") || !text.contains("r8 = (b0[5] == 0u) ? b0[3] : r6;") ||
            !text.contains("word128_0 = r7 < shape0.y") ||
            !text.contains("ArchiveVertexOut{float4(as_type<float>(r5), as_type<float>(r3)") ||
            !text.contains("float4(as_type<float>(r5), as_type<float>(r3), 0.0f, 0.0f), "
                           "float4(as_type<float>(word128_1), as_type<float>(r3)"))
            throw std::runtime_error("wrong inline move, scalar selection or saved export");
        for (Word input : {0u,0x80000000u}) {
            std::array<Word,8> table{0x2000,24u << 16,2,0x4dfac,0x14204,input};
            std::array<Word,2> users{0x1000,0};
            const ps5::gpu::Snapshot memory[]{{0x1000,{reinterpret_cast<const uint8_t*>(table.data()),sizeof(table)}}};
            auto bound = archive_graphics::bind(stage.reads,users,memory);
            auto actual = archive_graphics::descriptor<4>(stage.buffers.front().descriptor,stage.reads,bound,users);
            if (actual != std::array<Word,4>{0x2000,24u << 16,2,input ? 0x14204u : 0x4dfacu})
                throw std::runtime_error("wrong descriptor snapshot across inline move");
        }
        reject(program,25,1u << 8); // scalar table still pending
        reject(program,37,1); // XY still pending at PARAM1
        reject_at(after_position({seed,1,seed5,2,lo,clear9,select5}),29); // missing comparison
        // Scalar, VCC, vector and floating sources, another unary operation.
        for (Word op : {0x7e120204u,0x7e12026au,0x7e120307u,0x7e1202f2u,0x7e125d07u})
            reject_at(after_position({seed,1,seed5,2,lo,eq4,op,select5}),29);
        reject_at(after_position({seed,1,seed5,2,lo,eq4,0x7e1202ff,0,select5}),29);
        reject_at(after_position({seed,1,seed5,2,lo,eq4,0x7e1202f9,0x00160607,select5}),29);
        for (Word op : {clear9,lo,eq4,exec4,save,0xbf800000u,select5 ^ 1u,
                        select5 ^ 0x100u,select5 ^ 0x10000u})
            reject_at(after_position({seed,1,seed5,2,lo,eq4,clear9,op,select5}),30);
        reject_at(after_position({seed,1,seed5,2,eq4,clear9,select5}),29);
        reject_at(after_position({seed,1,lo,eq4,clear9,select5}),28);
        reject_at(after_position({seed,1,seed5,2,load_lo,offset,eq4,clear9,select5,wait}),31);
        constexpr Word load5 = 0xf4200000 | (5u << 6) | 6u;
        reject_at(after_position({seed,1,seed5,2,lo,load5,offset,eq4,clear9,select5,wait}),32);
        (void)translate(after_position({seed,1,lo,load5,offset,wait,eq4,clear9,select5}));
        reject_at(after_position({load,offset,lo,eq4,clear9,select5,wait}),26);
        reject_at(after_position({lo,equal_lo,exec4,seed,1,eq4,clear9,select5}),30);
        reject_at(after_position({xy,args,seed,1,seed5,2,lo,eq4,clear9,select5,vmwait}),31);
        reject_at(guarded({seed,1,full,select_exec,save,execz | 2u,eq4,clear9,restore}),20);
    }
    reject_at(after_position({eq4,select5}),23); // undefined scalar
    reject_at(after_position({seed,1,eq4 | 0x100,select5}),25); // nonzero inline
    reject_at(after_position({seed,1,eq4 | 0x10000,select5}),25); // inequality
    reject_at(after_position({seed,1,lo,equal_lo,exec4,eq4,select5}),28); // mask
    reject_at(after_position({seed,1,load,offset,eq4,select5,wait}),27); // pending replacement
    (void)translate(after_position({seed,1,load,offset,wait,lo,eq4,select5}));
    reject_at(after_position({lo,equal_lo,exec4,seed,1,eq4,select5}),29); // s5 was a mask half
    reject_at(after_position({seed,1,seed5,2,load_lo,offset,eq4,select5,wait}),30);
    reject_at(after_position({seed,1,lo,eq4,select5}),27); // missing old s5
    reject_at(after_position({seed,1,seed5,2,eq4,select5}),28); // missing VCC
    reject_at(after_position({lo,equal_lo,select5}),25); // different comparison
    for (Word op : {lo,eq4,exec4,select5 ^ 0x100u,select5 ^ 0x10000u,0xbf800000u})
        reject_at(after_position({seed,1,seed5,2,lo,eq4,op,select5}),29);
    reject_at(after_position({seed,1,seed5,2,lo,eq4,select5,select5}),30);
    reject_at(guarded({seed,1,full,select_exec,save,execz | 1u,eq4,restore}),20);
    {
        auto first = position_first();
        first.insert(first.begin()+9,{seed,1});
        first.insert(first.begin()+20,eq4);
        reject_at(first,20); // connectivity still owed
    }

    // A retired DWORD supplies an unsigned index before POS0. Either replace
    // s12:13 in place or select the low VCC result into the descriptor.
    auto across_position = [&](Word index_op, Word bits, Word control, bool in_place = false) {
        auto program = fixture(20,7);
        program.insert(program.end()-3,{0xf4080304,offset,wait,index_op,bits});
        program.insert(program.end()-1,{add_lo,control});
        if (in_place) program.insert(program.end()-1,0x948c6a0c);
        else program.insert(program.end()-1,{0x94ea6a0c,seed,1,eq4,select15});
        program.insert(program.end()-1,{xy,args,vmwait});
        return program;
    };
    constexpr Word index14 = 0x93eaff0e;
    constexpr Word one_bit = (1u << 16) | 5u;
    struct FieldCase { Word bits, control; bool in_place; };
    for (auto [bits,control,in_place] : {FieldCase{pair_bits,12u << 16,false},
                                        {one_bit,(16u << 16) | 12u,false},
                                        {pair_bits,12u << 16,true},
                                        {one_bit,48u << 16,true}}) {
        const auto stage = decode(across_position(index14,bits,control,in_place));
        if (!stage.source.contains("r9 = vertex_extract64(b0[0], b0[1], r8, false);") ||
            !stage.source.contains("r10 = vertex_extract64(b0[0], b0[1], r8, true);"))
            throw std::runtime_error("lost pre-export field or pair");
        for (Word index : {0u,1u,2u,3u}) {
            std::array<Word,4> table{0x89abcdef,0x76543210,(index << 5) | 3u,0};
            std::array<Word,2> users{0x1000,0};
            const ps5::gpu::Snapshot memory[]{{0x1000,{reinterpret_cast<const uint8_t*>(table.data()),sizeof(table)}}};
            const auto bound = archive_graphics::bind(stage.reads,users,memory);
            const auto actual = archive_graphics::descriptor<4>(stage.buffers.at(0).descriptor,stage.reads,bound,users);
            // Check both words for a 48-bit field starting at bit 0 or 16.
            constexpr Word slots[]{0xdef,0x9ab,0x210,0x654};
            if (in_place) {
                table[0] = bits == pair_bits ? slots[index] : (index & 1 ? 0x321089abu : 0x89abcdefu);
                table[1] = bits == pair_bits ? 0u : (index & 1 ? 0x7654u : 0x3210u);
            } else table[3] = bits == pair_bits ? slots[index] : (index & 1 ? 0x2108u : 0x9abcu);
            if (actual != table) throw std::runtime_error("wrong pre-export extraction");
        }
    }
    reject_at(across_position(0x946aff0e,pair_bits,12u << 16),30); // signed index
    reject_at(across_position(index14,(3u << 16) | 5u,12u << 16),30);
    reject_at(across_position(index14,pair_bits,17u << 16),30);
    reject_at(across_position(index14,one_bit,49u << 16,true),30);
    reject_at(across_position(index14,pair_bits,0,true),30);
    auto replaced = across_position(index14,pair_bits,12u << 16);
    replaced.insert(replaced.begin()+28,lo);
    reject_at(replaced,31); // stale index
    auto pending_high = across_position(index14,pair_bits,12u << 16);
    pending_high.insert(pending_high.begin()+30,{load_lo + (1u << 6),offset});
    reject_at(pending_high,32); // destination high still pending

    // Extract a 48-bit field into VCC. Its low word is the alternate
    // descriptor control and its high word is the byte offset. Replace
    // both after issue, before PARAM1 consumes the overlapping load.
    for (Word width : {3u,4u}) {
        using namespace archive_graphics;
        using namespace ps5::gpu;
        const Word op = width == 3 ? 0xe0082004 : 0xe00c2004;
        constexpr Word operands = 0x6b030809; // v[8:...], v9, s[12:15], VCC_HI
        auto program = fixture(20,7);
        program.insert(program.end()-3,{0xf40c0304,offset,wait,hi,0,0x93eaff13,one_bit});
        program.insert(program.end()-1,{
            add_lo,48u << 16,0x94ea6a10,0xbf068012,select15,
            0xf8000203,0x0709,op,operands,0x880f8080,hi,0,vmwait,
            width == 3 ? 0xf8000217u : 0xf800021fu,0x0b0a0908
        });
        constexpr unsigned read = 37;
        const auto stage = decode(program);
        const auto& req = stage.buffers.at(0);
        if (stage.buffers.size() != 1 || req.formatted_words != width ||
            req.formatted_offset != 4 || req.extent != 4+4*width)
            throw std::runtime_error("wrong VCC high read range");
        std::string exports = "float4(as_type<float>(r5), as_type<float>(r3), 0.0f, 0.0f), float4(";
        for (unsigned j = 0; j < width; ++j) {
            const auto lane = "word" + std::to_string(4*read) + "_" + std::to_string(j);
            if (!stage.source.contains(lane + " = r5 < shape0.y ? data0[r5 * shape0.x + " +
                                       std::to_string(j+1) + "u] : 0u;"))
                throw std::runtime_error("lost pre-load address");
            if (j) exports += ", ";
            exports += "as_type<float>(" + lane + ")";
        }
        exports += width == 3 ? ", 0.0f)" : ")";
        if (!stage.source.contains("ArchiveVertexOut{float4(as_type<float>(r5), as_type<float>(r3)") ||
            !stage.source.contains(exports))
            throw std::runtime_error("wrong VCC high export order");

        std::array<Word,2> users{0x1000,0};
        std::array<Word,8> table{0x2000,24u << 16,2};
        std::array<uint8_t,48> data{};
        auto view = [&](unsigned bytes) {
            const Snapshot memory[]{{0x1000,{reinterpret_cast<const uint8_t*>(table.data()),sizeof(table)}},
                                    {0x2000,{data.data(),bytes}}};
            auto bound = archive_graphics::bind(stage.reads,users,memory);
            auto desc = descriptor<4>(req.descriptor,stage.reads,bound,users);
            if (desc != std::array<Word,4>{0x2000,24u << 16,2,0x4dfac})
                throw std::runtime_error("wrong selected VCC descriptor");
            return indexed_view(req,desc,memory,stage.reads,bound,users);
        };
        for (Word choice : {0u,1u}) for (Word index : {0u,1u}) {
            table[3] = choice ? 0x14204 : 0x4dfac;
            table[6] = choice;
            table[7] = index << 5;
            auto field_value = [&](Word bias) {
                const uint64_t bits = ((uint64_t(bias) << 32) | (choice ? 0x4dfac : 0x14204)) << (16*index);
                table[4] = Word(bits);
                table[5] = Word(bits >> 32);
            };
            field_value(4);
            const auto result = view(48);
            if (result.address != 0x2004 || result.stride != 24 || result.bytes.size() != 44)
                throw std::runtime_error("stale VCC high field");
            for (Word bias : {4u,2u,8u,0xfffcu}) {
                field_value(bias);
                try { (void)view(bias == 4 ? 47 : 48); }
                catch (const Error&) { continue; }
                throw std::runtime_error("accepted out-of-bounds VCC high read");
            }
        }
        // Compare the new low word either side of the indexed read.
        // The mask replaces both words before VM retirement. PARAM1
        // snapshots the load before V_CNDMASK writes Y for PARAM2.
        constexpr Word exec_vcc = 0x85ea807e, args_vcc = 261u | (264u << 9) | (106u << 18);
        for (bool gap : {false,true}) for (Word input : {0u,0x80000000u}) {
            auto scheduled = program;
            scheduled.erase(scheduled.begin()+read+3,scheduled.begin()+read+5); // remove high reset
            scheduled.insert(scheduled.begin()+read+(gap ? 0 : 2),{init_lo,input,equal_lo});
            constexpr unsigned pick = read+5;
            scheduled.insert(scheduled.begin()+pick,exec_vcc);
            scheduled.insert(scheduled.end()-1,{choose9,args_vcc,0xf8000223,0x0709});
            const auto result = decode(scheduled);
            const auto& text = result.source;
            const auto& saved = result.buffers.at(0);
            const auto x = "word" + std::to_string(4*(read+(gap ? 3 : 0))) + "_0";
            if (result.buffers.size() != 1 || saved.descriptor != req.descriptor ||
                saved.base_offset != req.base_offset || saved.extent != req.extent ||
                !text.contains("r15 = (0u == r13) ? " + x + " : id;") ||
                !text.contains("float4(as_type<float>(" + x + "),") ||
                !text.contains("float4(as_type<float>(r15), as_type<float>(r3)"))
                throw std::runtime_error("lost VCC selection, read or export");

            // Evaluate the emitted OR and equality against a distinct
            // loaded X and vertex ID for both comparison outcomes.
            unsigned lhs, rhs;
            const auto at = text.find("uint r13 = ");
            if (at == std::string::npos ||
                std::sscanf(text.c_str()+at,"uint r13 = %uu | %uu;", &lhs,&rhs) != 2 ||
                ((lhs | rhs) == 0 ? 13u : 1u) != (input ? 1u : 13u))
                throw std::runtime_error("wrong VCC mask outcome");

            reject(scheduled,pick,1); // EXEC high
            reject(scheduled,pick,0x807e ^ 0x7e80); // inverted selection
            reject(scheduled,pick,1u << 8); // nonzero
            reject(scheduled,pick,1u << 16); // VCC high
            reject(scheduled,pick+2,1); // incomplete VM wait
            auto stale = scheduled;
            stale.insert(stale.begin()+pick,0x88068080); // SCC only
            reject_at(stale,pick+1);
            auto early = scheduled;
            early[pick+2] = 0xbf8cff0f; // export wait
            reject_at(early,pick+3);
            auto reuse = scheduled;
            reuse.insert(reuse.begin()+pick+1,{op,0x6b030c05}); // idle v12+, ready v5
            reject_at(reuse,pick+1); // mask cannot supply another byte offset
            if (!gap) {
                auto pending = scheduled;
                pending.insert(pending.begin()+pick-1,{0xf4000004u | (107u << 6),offset});
                reject_at(pending,pick+2); // high replacement pending at selection
            }
            for (Word half : {106u,107u}) {
                auto scalar = scheduled;
                scalar.insert(scalar.begin()+pick+1,0x7e180200u | half); // idle v12
                reject_at(scalar,pick+1);
                auto partial = scheduled;
                partial.insert(partial.begin()+pick+1,0x88008080u | (half << 16));
                reject_at(partial,pick+6);
            }
        }
        reject(program,read,0x1000); // OFFEN
        reject(program,read+1,1u << 24); // low word
        auto missing = program;
        missing[read+1] ^= 2u << 16;
        reject_at(missing,read); // undefined s4:7 descriptor
        reject(program,read+5,1); // partial VM wait
        for (Code gap : {Code{0x7d840a83},Code{0xf4000004u | (107u << 6),offset},
                         Code{op,operands},Code{op,0x6b030a05}}) {
            auto bad = program;
            bad.insert(bad.begin()+read,gap.begin(),gap.end());
            reject_at(bad,read+gap.size()); // predicate, pending high, index or destination
        }
        auto undefined = fixture(20,7);
        undefined.insert(undefined.end()-1,{0xf4080304,offset,wait,lo,op,operands,vmwait});
        reject_at(undefined,27); // missing high
        auto first = position_first();
        first.insert(first.begin()+9,{hi,4});
        first.insert(first.begin()+20,{op,operands,vmwait});
        reject_at(first,20); // connectivity still owed
    }

    // The two-bit index selects one of four origins. Both helper calls
    // must use the old field, including when the low result replaces it.
    constexpr Word index_lo = 0x93eaff6a, extract4 = 0x94ea6a04;
    constexpr Word two_bits = 2u << 16;
    auto pair_code = [&](Word index, Word control) {
        return Code{seed,0x89abcdef,seed5,0x76543210,init_lo,index,index_lo,two_bits,
                    add_lo,control,extract4};
    };
    for (Word index : {0u,1u,2u,3u}) {
        auto body = pair_code(index,12u << 16);
        body.insert(body.end(),{0x7e12026a,0x7e0e026b,0xf8000203,0x0709});
        auto text = translate(after_position(body));
        if (!text.contains("r8 = 0u | " + std::to_string(index) + "u;") ||
            !text.contains("r9 = (r8 >> 0u) & 3u;") || !text.contains("r10 = r9 << 4u;") ||
            !text.contains("r11 = r10 + 786432u;") ||
            !text.contains("r12 = vertex_extract64(r6, r7, r11, false);") ||
            !text.contains("r13 = vertex_extract64(r6, r7, r11, true);") ||
            !text.contains("r14 = r12;") || !text.contains("r15 = r13;") ||
            !text.contains("ArchiveVertexOut{float4(as_type<float>(r5), as_type<float>(r3)") ||
            !text.contains("), float4(as_type<float>(r14), as_type<float>(r15)"))
            throw std::runtime_error("aliased field or pair export mismatch");
    }
    (void)translate(after_position(pair_code(3,16u << 16))); // ends exactly at bit 64
    for (Word bad : {0u,17u << 16,65u << 16,127u << 16,0x100040u,0x100001u})
        reject_at(after_position(pair_code(0,bad)),33);
    auto pair_body = pair_code(1,12u << 16);
    pair_body[7] = 3u << 16; // shift could spill beyond the offset
    reject_at(after_position(pair_body),33);
    pair_body[7] = two_bits;
    for (unsigned missing : {0u,2u}) {
        auto partial = pair_body;
        partial.erase(partial.begin()+missing,partial.begin()+missing+2);
        reject_at(after_position(partial),31);
    }
    for (Word op : {extract4 | 1u,0x94856a04u,0x94ea6b04u}) {
        auto wrong = pair_body;
        wrong.back() = op;
        reject_at(after_position(wrong),33);
    }
    for (Word write : {lo,0x7d840a83u}) {
        auto stale = pair_body;
        stale.insert(stale.end()-1,write);
        reject_at(after_position(stale),34);
    }
    auto pending_pair = pair_body;
    pending_pair.insert(pending_pair.end()-1,{load,offset});
    pending_pair.push_back(wait);
    reject_at(after_position(pending_pair),35);
    pending_pair.insert(pending_pair.end()-2,wait);
    pending_pair.pop_back();
    (void)translate(after_position(pending_pair));
    constexpr Word into4 = 0x94846a04, into6 = 0x94866a04;
    for (Word op : {exec4,extract4,into4}) {
        auto first = position_first();
        first.insert(first.begin()+18,op);
        reject_at(first,18);
        reject_at(guarded({full,select_exec,save,execz | 1,op,restore}),18);
    }
    auto scalar_pair = pair_code(1,12u << 16);
    scalar_pair.back() = into6;
    (void)translate(after_position(scalar_pair));
    for (Word op : {into6 | 1u,into6 ^ 0x100u,0x94e66a04u}) {
        auto wrong = scalar_pair;
        wrong.back() = op;
        reject_at(after_position(wrong),33);
    }
    auto no_high = scalar_pair;
    no_high.erase(no_high.begin()+2,no_high.begin()+4);
    reject_at(after_position(no_high),31);
    for (Word write : {lo,0x7d840a83u}) {
        auto stale = scalar_pair;
        stale.insert(stale.end()-1,write);
        reject_at(after_position(stale),34);
    }
    auto masked = scalar_pair;
    masked.insert(masked.begin()+4,{lo,equal_lo,exec4});
    reject_at(after_position(masked),36); // predicate is not a scalar source
    auto replaced_mask = masked;
    replaced_mask.back() = 0x94846a06;
    replaced_mask.insert(replaced_mask.begin(),{0x8806ff80,1,0x8807ff80,2});
    replaced_mask.insert(replaced_mask.end(),{choose9,args4});
    reject_at(after_position(replaced_mask),41); // scalar result kills the old predicate
    for (Word dst : {4u,5u,6u,7u}) {
        auto pending = scalar_pair;
        pending.insert(pending.end()-1,{0xf4200006u | (dst << 6),offset});
        pending.push_back(wait);
        reject_at(after_position(pending),35);
        std::swap(pending.back(),pending[pending.size()-2]);
        (void)translate(after_position(pending));
    }

    // Overwrite v5 after reading its old value. Evaluate the emitted operands
    // on the host against fixed results, including wrap and masked counts.
    constexpr Word add_shift = 0xd7470005, rhs = 261u << 9;
    struct ShiftCase { Word lhs, id, count, expected; };
    for (ShiftCase t : {ShiftCase{~0u,3,0,2}, {3,4,1,14}, {~0u,3,2,8},
                        {1,2,31,0x80000000}, {4,3,32,7}, {1,2,33,6}, {1,1,64,2}}) {
        for (Word reg : {20u,106u,107u}) {
            const auto text = translate(guarded({0xbe8003ff | (reg << 16),t.lhs,
                add_shift,reg | rhs | ((128 + t.count) << 18)}));
            const auto pos = text.find("uint r0 = ");
            unsigned lhs, count;
            int end = 0;
            if (pos == std::string::npos ||
                std::sscanf(text.c_str()+pos,"uint r0 = (%uu + id) << (%uu & 31u);%n",
                            &lhs,&count,&end) != 2 || !end ||
                ((lhs + t.id) << (count & 31u)) != t.expected || !text.contains("7u & r0"))
                throw std::runtime_error("incorrect primitive add-shift");
        }
    }
    constexpr Word inputs_hi = 107u | rhs | (129u << 18);
    auto shifted_id = guarded({0xbeeb0381,add_shift,inputs_hi});
    for (Word bit : {8u,11u,14u,15u}) reject(shifted_id,15,1u << bit);
    for (Word bit : {27u,29u,31u}) reject(shifted_id,16,1u << bit);
    reject(shifted_id,16,(261u ^ 300u) << 9); // missing vector
    reject(shifted_id,16,(129u ^ 261u) << 18); // non-inline shift
    reject_at(guarded({add_shift,inputs_hi}),14);
    reject_at(guarded({0xbeeb0381,0x7d840a83,add_shift,inputs_hi}),16);
    reject_at(guarded({0xbe840381,load,offset,add_shift,inputs_hi ^ 107u ^ 4u}),17);
    {
        // v5 = ((v5 * v8) + v10) * 2, with a rounded binary32 product.
        constexpr Word mad5 = 0xd5410005, args = 261u | (264u << 9) | (266u << 18) | (1u << 27);
        auto scaled = [&](float x, float y, float z, float expected) {
            const auto src = translate(guarded({0x7e0a02ff,std::bit_cast<Word>(x),
                                                0x7e1002ff,std::bit_cast<Word>(y),
                                                0x7e1402ff,std::bit_cast<Word>(z),mad5,args}));
            if (!src.contains("#pragma clang fp contract(off)") ||
                !src.contains("float p3 = as_type<float>(r0) * as_type<float>(r1);") ||
                !src.contains("r3 = as_type<uint>((p3 + as_type<float>(r2)) * 2.0f);") ||
                !src.contains("7u & r3"))
                throw std::runtime_error("incorrect scaled MAD order or overlap");
            volatile float product = x * y;
            const float sum = product + z;
            if (std::ldexp(sum,1) != expected)
                throw std::runtime_error("incorrect scaled MAD result");
        };
        // Fusing the first case gives 2^-45. Scaling the product early overflows in the second.
        scaled(-0x1.000002p0f,0x1.fffffcp-1f,1.0f,0.0f);
        scaled(0x1.fffffep127f,1.0f,-0x1.fffffep126f,0x1.fffffep127f);

        constexpr Word mad9 = 0xd5410009, init10 = 0x7e1402f2;
        const auto code = guarded({init10,mad9,args});
        (void)translate(code);
        for (unsigned bit = 8; bit < 16; ++bit) reject(code,15,1u << bit);
        for (unsigned bit = 28; bit < 32; ++bit) reject(code,16,1u << bit);
        reject(code,16,3u << 27); // scale by four
        reject(code,15,mad9 ^ 0xd54b0009u); // scaled FMA
        for (unsigned shift : {0u,9u,18u}) {
            const Word input = (args >> shift) & 511u;
            reject_at(guarded({0xbe940381,init10,mad9,args ^ ((input ^ 20u) << shift)}),16); // ready s20
            reject(code,16,(input ^ 242u) << shift); // ready inline 1
            reject(code,16,(input ^ 286u) << shift); // undefined v30
            // Overwrite each defined input with a load. Only the wait makes it readable.
            const Word load_args = 0x80030005u | ((input & 255u) << 8);
            (void)translate(guarded({init10,0xe0002000,load_args,0xbf8c3f70,mad9,args}));
            reject_at(guarded({init10,0xe0002000,load_args,mad9,args,0xbf8c3f70}),17);
        }
    }
    constexpr Word mac5 = 0xd51f0005, fmac5 = 0xd52b0005, vectors = 261u | (264u << 9);
    for (Word neg : {1u << 29,1u << 30}) {
        const std::string x = neg == (1u << 29) ? "-as_type<float>(id)" : "as_type<float>(id)";
        const std::string y = neg == (1u << 30) ? "-as_type<float>(inst)" : "as_type<float>(inst)";
        const auto mac = translate(guarded({mac5,vectors | neg}));
        const auto fused = translate(guarded({fmac5,vectors | neg}));
        if (!mac.contains("#pragma clang fp contract(off)") ||
            !mac.contains("float p0 = " + x + " * " + y + ";") ||
            !mac.contains("r0 = as_type<uint>(p0 + as_type<float>(id));") ||
            !fused.contains("r0 = as_type<uint>(fma(" + x + ", " + y + ", as_type<float>(id)));") ||
            !mac.contains("7u & r0") || !fused.contains("7u & r0"))
            throw std::runtime_error("MAC rounding, negation or accumulator mismatch");
    }
    // -(1+2^-23)*(1-2^-23)+1 rounds to zero only with separate operations.
    volatile float product32 = -0x1.000002p0f * 0x1.fffffcp-1f;
    if (product32 + 1.0f != 0.0f || std::fma(-0x1.000002p0f,0x1.fffffcp-1f,1.0f) != 0x1p-46f)
        throw std::runtime_error("binary32 cancellation mismatch");
    for (Word acc : {0u,0x80000000u,0x7fc01234u}) {
        const auto src = translate(guarded({0x7e0c02ff,acc,0xd51f0006,vectors | (1u << 29)}));
        if (!src.contains("r0 = " + std::to_string(acc) + "u;") ||
            !src.contains("r1 = as_type<uint>(p1 + as_type<float>(r0));"))
            throw std::runtime_error("MAC lost original accumulator");
    }
    if (!translate(guarded({0xd51f0008,vectors | (1u << 30)})).contains("p0 + as_type<float>(inst)"))
        throw std::runtime_error("MAC negated aliased accumulator");
    const auto negated = guarded({mac5,vectors | (1u << 29)});
    for (unsigned bit = 8; bit < 16; ++bit) reject(negated,14,1u << bit);
    for (unsigned bit = 18; bit < 32; ++bit) reject(negated,15,1u << bit);
    reject(negated,14,5u ^ 30u); // undefined accumulator
    reject(negated,15,5u ^ 30u); // undefined first input
    reject(negated,15,(8u ^ 30u) << 9);
    // Only the separate product accepts an SGPR. Check which operand carries
    // the sign in the source, since the two products compare equal numerically.
    struct MacCase { Word scalar, input, acc, expected; };
    for (Word neg : {1u << 29,1u << 30}) {
        const Word scalar_mac = 20u | (264u << 9) | neg;
        const bool negate_scalar = neg == (1u << 29);
        for (MacCase t : {MacCase{0x3f800001,0x3f7ffffe,0x3f800000,0},
                          {0,0x3f800000,0x80000000,0x80000000},
                          {0x80000000,0x3f800000,0x80000000,0},
                          {0x3f800000,0,0x80000000,0x80000000},
                          {0x3f800000,0x80000000,0x80000000,0},
                          {0x7f800000,0x40000000,0,0xff800000},
                          {0x40000000,0xff800000,0,0x7f800000},
                          {0x7f800000,0,0,0x7fc00000}, {0x7fc01234,0,0,0x7fc00000},
                          {0x40000000,0x7fc01234,0,0x7fc00000}}) {
            const auto text = translate(guarded({0xbe9403ff,t.scalar,mac5,scalar_mac}));
            const auto pos = text.find("float p0 = ");
            unsigned bits;
            int end = 0;
            const auto format = negate_scalar ?
                "float p0 = -as_type<float>(%uu) * as_type<float>(inst); uint r0 = as_type<uint>(p0 + as_type<float>(id));%n" :
                "float p0 = as_type<float>(%uu) * -as_type<float>(inst); uint r0 = as_type<uint>(p0 + as_type<float>(id));%n";
            if (pos == std::string::npos || !text.contains("#pragma clang fp contract(off)") ||
                std::sscanf(text.c_str()+pos,format,&bits,&end) != 1 ||
                !end || bits != t.scalar || !text.contains("7u & r0"))
                throw std::runtime_error("scalar MAC operands or contraction mismatch");
            const float x = std::bit_cast<float>(bits), y = std::bit_cast<float>(t.input);
            volatile float product = negate_scalar ? -x * y : x * -y;
            const float result = product + std::bit_cast<float>(t.acc);
            if (std::isnan(result) ? t.expected != 0x7fc00000 : std::bit_cast<Word>(result) != t.expected)
                throw std::runtime_error("scalar MAC binary32 mismatch");
        }
        const Word loaded_mac = 4u | (261u << 9) | neg;
        const auto alias_mac = translate(guarded({load,offset,wait,mac5,loaded_mac}));
        if (!alias_mac.contains(negate_scalar ?
                "float p0 = -as_type<float>(b4[0]) * as_type<float>(id);" :
                "float p0 = as_type<float>(b4[0]) * -as_type<float>(id);") ||
            !alias_mac.contains("p0 + as_type<float>(id)"))
            throw std::runtime_error("scalar MAC lost aliased accumulator");
        reject_at(guarded({mac5,loaded_mac}),14);
        reject_at(guarded({0xbe840381,load,offset,mac5,loaded_mac}),17);
        reject_at(guarded({load,offset,wait | 0x100,mac5,loaded_mac}),17);
        reject_at(guarded({0xbe940381,full,select_exec,mac5,scalar_mac}),17);
        // XY replaces v8 and v9. Neither the old v8 nor the pending load
        // can supply a multiplicand or accumulator before vmcnt reaches zero.
        constexpr Word xy_id = 0x80030805, mac8 = 0xd51f0008;
        const Word by_id = 20u | (261u << 9) | neg;
        reject_at(guarded({0xbe940381,xy,xy_id,mac5,scalar_mac,vmwait}),17);
        reject_at(guarded({0xbe940381,xy,xy_id,mac8,by_id,vmwait}),17);
        const auto retired_mac = translate(guarded({0xbe940381,xy,xy_id,vmwait,mac8,by_id}));
        if (!retired_mac.contains("p0 + as_type<float>(word60_0)"))
            throw std::runtime_error("scalar MAC lost retired accumulator");
        const auto scalar_case = guarded({0xbe940381,mac5,scalar_mac});
        reject(scalar_case,15,mac5 ^ fmac5);
        reject(scalar_case,15,5u ^ 30u);
        reject(scalar_case,16,(264u ^ 286u) << 9); // undefined vector
        reject(scalar_case,16,(264u ^ 20u) << 9); // second scalar
        for (unsigned bit = 8; bit < 16; ++bit) reject(scalar_case,15,1u << bit);
        for (unsigned bit = 18; bit < 32; ++bit) reject(scalar_case,16,1u << bit);
    }
    reject(negated,15,261u ^ 128u); // inline input
    reject(negated,15,(264u ^ 128u) << 9);
    // VMUL writes back to its vector input. Clamp the signed product only.
    constexpr Word mul5 = 0x100a0af9, abs_scalar = 0x06a60614, clamp_scalar = 0x26862614;
    constexpr Word signed_clamp = 0x06862614, loaded_clamp = 0x06862604;
    struct MulCase { Word scalar, input, expected; };
    for (MulCase t : {MulCase{0xc0000000,0xbe800000,0x3f000000}, // -2 * -0.25
                      {0xc0000000,0x3e800000,0}, {0x40000000,0xbe800000,0},
                      {0x40000000,0x3f400000,0x3f800000}, {0x3f000000,0x3f000000,0x3e800000},
                      {0,0x3f800000,0}, {0x3f800000,0x80000000,0},
                      {0x7f800000,0x40000000,0x3f800000}, {0xff800000,0x40000000,0},
                      {0,0x7f800000,0}, {0x7fc01234,0x3f800000,0}, {0x3f800000,0xffc01234,0}}) {
        const auto text = translate(guarded({0xbe9403ff,t.scalar,0x7e0a02ff,t.input,mul5,signed_clamp}));
        const auto pos = text.find("uint r0 = ");
        unsigned input, scalar;
        int end = 0;
        if (pos == std::string::npos ||
            std::sscanf(text.c_str()+pos,"uint r0 = %uu; uint r1 = as_type<uint>("
                        "saturate(as_type<float>(%uu) * as_type<float>(r0)));%n",&input,&scalar,&end) != 2 ||
            !end || scalar != t.scalar || input != t.input || !text.contains("7u & r1"))
            throw std::runtime_error("incorrect clamped product or destination");
        const float product = std::bit_cast<float>(scalar) * std::bit_cast<float>(input);
        const float result = product > 0 ? std::min(product,1.0f) : 0.0f;
        if (std::bit_cast<Word>(result) != t.expected)
            throw std::runtime_error("clamped binary32 product mismatch");
    }
    const auto retired = guarded({load,offset,wait,mul5 ^ ((5u ^ 8u) << 9),loaded_clamp});
    const auto retired_src = translate(retired);
    if (!retired_src.contains("r0 = as_type<uint>(saturate(as_type<float>(b4[0]) * as_type<float>(inst)));") ||
        !retired_src.contains("7u & r0"))
        throw std::runtime_error("lost retired scalar product");
    reject_at(guarded({mul5,loaded_clamp}),14);
    reject_at(guarded({0xbe840381,load,offset,mul5,loaded_clamp}),17);
    reject_at(guarded({load,offset,wait | 0x100,mul5,loaded_clamp}),17);
    reject_at(guarded({0xbe940381,full,select_exec,mul5,signed_clamp}),17); // mask replaces s20
    reject_at(guarded({0xbe940381,0xe0042000,0x80030505,mul5,signed_clamp}),17);
    for (Word src : {106u,107u,128u,242u})
        reject_at(guarded({0xbeea0381,0xbeeb0381,mul5,0x06862600u | src}),16);
    constexpr Word abs_vector_lo = 0x2686066a, clamp_lo = 0x2686266a;
    if (!translate(guarded({load_lo,offset,wait,mul5,abs_vector_lo})).contains(
            "as_type<float>(b4[0]) * abs(as_type<float>(id))"))
        throw std::runtime_error("retired VCC word missing");
    reject_at(guarded({0xbeea0381,load_lo,offset,mul5,abs_vector_lo}),17);
    reject_at(guarded({load_lo,offset,wait | 0x100,mul5,clamp_lo}),17);
    reject_at(guarded({0x7d840a83,0xbeeb0381,mul5,abs_vector_lo}),16); // high cannot restore low
    reject_at(guarded({0xbeeb0381,mul5,abs_vector_lo}),15); // high alone
    reject_at(guarded({0xbeea0381,0x7d840a83,mul5,clamp_lo}),16); // mask replaces word
    constexpr Word clamp_hi = 0x2686266b, load_hi = load_lo + (1u << 6);
    // A scalar write owns just its DWORD, independently of the wave width.
    const auto high = guarded({0x7d840a83,0x926b9787,0xbeea0380,mul5,clamp_hi,0x7e100305});
    if (!translate(high).contains("saturate(as_type<float>(1065353216u) * abs(as_type<float>(id)))") ||
        !translate(guarded({load_hi,offset,wait,mul5,clamp_hi})).contains(
            "saturate(as_type<float>(b4[0]) * abs(as_type<float>(id)))"))
        throw std::runtime_error("lost high VCC scalar product");
    reject_at(guarded({0xbeea0381,mul5,clamp_hi}),15);
    reject_at(guarded({0xbeeb0381,0x7d840a83,0xbeea0381,mul5,clamp_hi}),17);
    reject_at(guarded({0xbeeb0381,load_hi,offset,mul5,clamp_hi}),17);
    reject_at(guarded({load_hi,offset,wait | 0x100,mul5,clamp_hi}),17);
    for (unsigned bit = 8; bit < 32; ++bit) reject(high,18,1u << bit);
    if (!translate(guarded({load,offset,wait,mul5,abs_scalar ^ 20u ^ 4u})).contains(
            "abs(as_type<float>(b4[0])) * as_type<float>(id)"))
        throw std::runtime_error("retired scalar absolute source missing");
    reject_at(guarded({load,offset,mul5,abs_scalar ^ 20u ^ 4u}),16);
    reject_at(guarded({full,select_exec,mul5,clamp_scalar}),16);
    for (Word flags : {abs_scalar,clamp_scalar,signed_clamp,abs_vector_lo,clamp_lo}) {
        const auto valid = guarded({0xbe940381,0xbeea0381,mul5,flags});
        (void)translate(valid);
        for (unsigned bit = 8; bit < 32; ++bit) {
            // Skip transitions to another supported multiply.
            if ((bit == 13 && flags != abs_scalar) ||
                (bit == 21 && flags == abs_scalar) ||
                (bit == 29 && (flags == abs_vector_lo || flags == clamp_scalar || flags == signed_clamp))) continue;
            reject(valid,17,1u << bit);
        }
        reject(valid,16,(5u ^ 30u) << 9);
    }
    {
        // v5 = (v5 + v8) * 2. Doubling both inputs first overflows.
        constexpr Word add = 0x060a10f9, flags = 0x06064605;
        const auto code = guarded({0x7e0a02ff,0x7f7fffff,0x7e1002ff,0xfeffffff,add,flags});
        const auto src = translate(code);
        unsigned x, y;
        int end = 0;
        const auto pos = src.find("uint r0 = ");
        if (pos == std::string::npos ||
            std::sscanf(src.c_str()+pos,"uint r0 = %uu; uint r1 = %uu; "
                        "uint r2 = as_type<uint>((as_type<float>(r0) + as_type<float>(r1)) * 2.0f);%n",
                        &x,&y,&end) != 2 || !end || !src.contains("7u & r2"))
            throw std::runtime_error("incorrect scaled add order or overlap");
        const float sum = std::bit_cast<float>(x) + std::bit_cast<float>(y);
        if (std::bit_cast<Word>(std::ldexp(sum,1)) != 0x7f7fffffu)
            throw std::runtime_error("incorrect scaled add result");

        for (unsigned bit = 8; bit < 32; ++bit)
            if (bit != 14) reject(code,19,1u << bit);
        reject(code,19,3u << 14); // scale by four
        reject(code,19,0x10100000u); // both negated, still scaled
        if (!translate(guarded({add,flags ^ (1u << 14)})).contains(
                "as_type<uint>(as_type<float>(id) + as_type<float>(inst));"))
            throw std::runtime_error("changed unscaled add");
        reject_at(guarded({add,flags ^ 5u ^ 30u}),14);
        reject_at(guarded({add ^ ((8u ^ 30u) << 9),flags}),14);
        // A pending load must invalidate the old input even when it was defined.
        constexpr Word add9 = add ^ ((5u ^ 9u) << 17); // independent destination
        for (Word reg : {5u,8u}) {
            const Word args = 0x80030005u | (reg << 8);
            (void)translate(guarded({0xe0002000,args,0xbf8c3f70,add9,flags}));
            reject_at(guarded({0xe0002000,args,add9,flags,0xbf8c3f70}),16);
        }
    }
    constexpr Word max5 = 0x200a0af9, max_flags = 0x06862680;
    const auto clamped_max = guarded({max5,max_flags});
    const auto max_src = translate(clamped_max);
    if (!max_src.contains("r0 = as_type<uint>(saturate(fmax(as_type<float>(0u), as_type<float>(id))));") ||
        !max_src.contains("7u & r0") ||
        !translate(guarded({0x200a0a80})).contains("r0 = as_type<uint>(fmax(as_type<float>(0u), as_type<float>(id)));"))
        throw std::runtime_error("incorrect maximum order, clamp or overlap");
    if (!translate(guarded({max5,0x068626f0})).contains("saturate(fmax(as_type<float>(1056964608u), as_type<float>(id)))"))
        throw std::runtime_error("lost inline half");
    // Every high bit belongs to a selector, modifier, register bank or reserved field.
    for (unsigned bit = 8; bit < 32; ++bit) reject(clamped_max,15,1u << bit);
    reject(clamped_max,15,128u ^ 20u); // SGPR
    reject(clamped_max,14,(5u ^ 30u) << 9); // missing VGPR
    reject(clamped_max,14,0x3e000000); // minimum
    for (Word bits : {0u,0x80000000u,0xbf800000u,0x3f000000u,0x40000000u,
                      0xff800000u,0x7f800000u,0x7fc01234u}) {
        const float y = std::bit_cast<float>(bits);
        const float value = std::fmax(0.0f,y);
        const float result = value <= 0 ? 0.0f : value > 1 ? 1.0f : value;
        const Word expected = bits == 0x3f000000 ? bits :
                              bits == 0x40000000 || bits == 0x7f800000 ? 0x3f800000 : 0;
        if (std::bit_cast<Word>(result) != expected)
            throw std::runtime_error("clamped maximum mismatch");
    }
    constexpr Word exp5 = 0x7e0a4af9, neg5 = 0x00160605;
    const auto exponential = guarded({exp5,neg5});
    if (!translate(exponential).contains("r0 = as_type<uint>(exp2(-as_type<float>(id)));") ||
        !translate(exponential).contains("7u & r0") ||
        !translate(guarded({0x7e0a4b05})).contains("exp2(as_type<float>(id))"))
        throw std::runtime_error("incorrect exponential sign or vector overlap");
    struct ExpCase { Word bits, expected; };
    for (ExpCase t : {ExpCase{0,0x3f800000}, {0x80000000,0x3f800000},
                      {0x40000000,0x3e800000}, {0xc0000000,0x40800000},
                      {0x7f800000,0}, {0xff800000,0x7f800000}, {0x7fc01234,0x7fc00000}}) {
        const auto text = translate(guarded({0x7e0a02ff,t.bits,exp5,neg5}));
        if (!text.contains("uint r0 = " + std::to_string(t.bits) + "u;") ||
            !text.contains("uint r1 = as_type<uint>(exp2(-as_type<float>(r0)));") ||
            !text.contains("7u & r1"))
            throw std::runtime_error("incorrect exponential operand");
        const float result = std::exp2(-std::bit_cast<float>(t.bits));
        if (std::isnan(std::bit_cast<float>(t.expected)) ? !std::isnan(result) :
            std::bit_cast<Word>(result) != t.expected)
            throw std::runtime_error("incorrect binary32 exponential");
    }
    for (unsigned bit = 8; bit < 32; ++bit) reject(exponential,15,1u << bit);
    reject_at(guarded({exp5,0x0016061e}),14); // undefined v30
    reject_at(guarded({0xe0042000,0x80030505,exp5,neg5}),16); // pending v5

    constexpr Word floor5 = 0x7e0a4800; // v_floor_f32 v5, src
    struct FloorCase { Word bits, expected; };
    for (FloorCase t : {FloorCase{0,0}, {0x80000000,0x80000000},
                        {0x3fc00000,0x3f800000}, {0xbfc00000,0xc0000000},
                        {0xbe800000,0xbf800000}, {0x7f7fffff,0x7f7fffff},
                        {0x7f800000,0x7f800000}, {0xff800000,0xff800000},
                        {0x7fc01234,0x7fc00000}}) {
        for (Word reg : {20u,106u,107u}) {
            const auto text = translate(guarded({0xbe8003ff | (reg << 16),t.bits,floor5 | reg}));
            const auto pos = text.find("uint r0 = ");
            unsigned bits;
            int end = 0;
            if (pos == std::string::npos ||
                std::sscanf(text.c_str()+pos,"uint r0 = as_type<uint>(floor(as_type<float>(%uu)));%n",
                            &bits,&end) != 1 || !end || bits != t.bits)
                throw std::runtime_error("incorrect floor operand");
            const float result = std::floor(std::bit_cast<float>(bits));
            if (std::isnan(std::bit_cast<float>(t.expected)) ? !std::isnan(result) :
                std::bit_cast<Word>(result) != t.expected)
                throw std::runtime_error("incorrect binary32 floor");
        }
    }
    const auto overlap = translate(guarded({floor5 | 261}));
    if (!overlap.contains("uint r0 = as_type<uint>(floor(as_type<float>(id)));") ||
        !overlap.contains("7u & r0")) throw std::runtime_error("floor lost vector overlap");
    reject_at(guarded({floor5 | 107}),14);
    reject_at(guarded({0xbeeb0381,0x7d840a83,floor5 | 107}),16);
    reject_at(guarded({0xbe840381,load,offset,floor5 | 4}),17);
    reject_at(guarded({floor5 | 300}),14);
    reject_at(guarded({floor5 | 129}),14);
    reject(guarded({floor5 | 249,0x00260605}),14,0); // SDWA ABS
    reject(guarded({floor5 | 249,0x00160605}),14,0); // SDWA NEG
    // Compare a complete VCC high word, then reuse it before the SCC branch.
    constexpr Word scalar_gt = 0xbf08806b, mov_id = 0x7e0a0308;
    for (Word value : {0u,1u,0x7fffffffu,0x80000000u,~0u}) {
        for (Word branch : {0xbf840001u,0xbf850001u}) {
            const auto src = translate(guarded({0xbeeb03ff,value,scalar_gt,0xbeeb0380,branch,mov_id}));
            const auto condition = std::to_string(value) + "u > 0u";
            const auto fallthrough = branch == 0xbf840001u ? condition : "!(" + condition + ")";
            if (!src.contains("(" + fallthrough + ") ? r0 : id"))
                throw std::runtime_error("unsigned SCC branch mismatch");
        }
    }
    constexpr Word select_word = 0x85068182; // s6 = SCC ? 2 : 1
    if (!translate(guarded({load,offset,wait,0xbf088104,select_word})).contains("(b4[0] > 1u) ? 2u : 1u") ||
        !translate(guarded({0xbf088081,empty,select_word})).contains("(0u == 1u) ? 2u : 1u"))
        throw std::runtime_error("retired scalar or replaced SCC mismatch");
    reject_at(guarded({load,offset,0xbf088104}),16);
    reject_at(guarded({scalar_gt}),14);
    reject_at(guarded({0xbeeb0381,0x7d840a83,scalar_gt}),16); // varying mask replaces both words
    // Both operations alias their source. The untouched VCC half remains a word.
    constexpr Word mul_lo = 0x936ac46a, add_hi = 0x816bc16b;
    const auto product = translate(guarded({0xbeea03ff,0x80000001,0xbeeb0381,full,
                                            mul_lo,select_word,scalar_gt}));
    if (!product.contains("r0 = 2147483649u * 4294967292u;") ||
        !product.contains("(0u == 0u) ? 2u : 1u"))
        throw std::runtime_error("low product clobbered SCC");
    const auto sum = translate(guarded({0xbeeb03ff,0x80000000,0xbeea0382,empty,
                                        add_hi,mul_lo,select_word}));
    if (!sum.contains("r0 = 2147483648u + 4294967295u;") ||
        !sum.contains("r1 = 2u * 4294967292u;") ||
        !sum.contains("((~(2147483648u ^ 4294967295u) & (2147483648u ^ r0) & 0x80000000u) != 0u) ? 2u : 1u"))
        throw std::runtime_error("signed add overflow or VCC alias mismatch");
    reject_at(guarded({0x7d840a83,mul_lo}),15);
    reject_at(guarded({0x7d840a83,add_hi}),15);
    for (Word write : {0x936a8182u,0x816b8182u})
        reject_at(guarded({0x7d840b05,write,0xbf870001,mov_id}),16);
    constexpr Word max_hi = 0x846b6a14, min_lo = 0x83ea806a;
    for (Word x : {0u,1u,0x7fffffffu,0x80000000u,~0u}) {
        for (Word y : {0u,1u,0x7fffffffu,0x80000000u,~0u}) {
            for (bool maximum : {false,true}) {
                const auto lhs = std::to_string(x) + "u", rhs_word = std::to_string(y) + "u";
                const auto cond = maximum ? "as_type<int>(" + lhs + ") > as_type<int>(" + rhs_word + ")" :
                                            lhs + " < " + rhs_word;
                // Replace the first input, then consume both halves before branching.
                const Word op = maximum ? 0x846b6a6b : 0x83ea6b6a;
                const Word branch = x == y ? 0xbf850001 : 0xbf840001;
                const auto src = translate(guarded({0xbeeb03ff,maximum ? x : y,0xbeea03ff,maximum ? y : x,
                    op,0x93066b6a,branch,mov_id}));
                const auto bit = x == y ? "!(" + cond + ")" : cond;
                if (!src.contains("r0 = (" + cond + ") ? " + lhs + " : " + rhs_word + ";") ||
                    !src.contains("r1 = " + (maximum ? rhs_word + " * r0" : "r0 * " + rhs_word) + ";") ||
                    !src.contains("(" + bit + ") ? r2 : id"))
                    throw std::runtime_error("scalar extremum or SCC lifetime mismatch");
            }
        }
    }
    if (!translate(guarded({0xbe940381,0xbeea0382,max_hi,min_lo,select_word})).contains("(2u < 0u) ? 2u : 1u"))
        throw std::runtime_error("inline minimum did not replace SCC");
    reject(guarded({0xbeea0381,max_hi}),15,0);
    for (Word op : {max_hi,min_lo}) {
        reject_at(guarded({0xbe940381,op}),15);
        reject_at(guarded({0xbe940381,0x7d840a83,op}),16);
    }
    for (Word op : {0x846b8182u,0x83ea8182u})
        reject_at(guarded({0x7d840b05,op,0xbf870001,mov_id}),16);
    constexpr Word neq20 = 0x7c1a28f9, pair20 = 0x86869480, neq_vcc = 0x7c1ad4f9;
    constexpr Word choose = 0xd5010005, inputs = 261u | (264u << 9);
    // Read the threshold before either word of s0:1 replaces it, or
    // before a later move replaces the independent threshold in s2.
    constexpr Word gt2 = 0x7c0804f9, pair0 = 0x86268005, literal2 = 0xbe8203ff;
    for (Word src : {0u,1u,2u}) {
        const Word gt = 0x7c0800f9 | (src << 9);
        const auto result = translate(guarded({0xbe8003ff | (src << 16),0xbf800000,gt,pair0,
                                               0xbe820380,choose,inputs}));
        if (!result.contains("(rdna_compare((id & 0x7fffffffu), 3212836864u, 4u)) ? inst : id;"))
            throw std::runtime_error("lost scalar threshold before predicate write");
    }
    constexpr Word load2 = 0xf4200000 | (2u << 6) | 6u;
    const auto gt_load = guarded({load2,offset,wait,gt2,pair0,choose,inputs});
    if (!translate(gt_load).contains("(rdna_compare((id & 0x7fffffffu), b4[0], 4u)) ? inst : id;"))
        throw std::runtime_error("wrong retired comparison threshold");
    reject_at(guarded({gt2,pair0}),14);
    reject_at(guarded({literal2,0,load2,offset,gt2,pair0}),18);
    reject_at(guarded({load2,offset,wait | 0x100,gt2,pair0}),17);
    for (Word half : {0u,1u}) {
        const Word write = 0xbe800381 | (half << 16);
        const Word pending = 0xf4200006 | (half << 6);
        reject_at(guarded({literal2,0,pending,offset,gt2,pair0}),18);
        reject_at(guarded({write,literal2,0,gt2,pair0,0x7e0a0200 | half}),19);
        reject_at(guarded({literal2,0,gt2,pair0,write,choose,inputs}),19);
    }
    // Copying to VCC cannot turn a lane result into a wave vote.
    for (Word branch : {0xbf860001u,0xbf870001u})
        reject_at(guarded({literal2,0,gt2,pair0,0xbeea0400,branch,mov_id}),19);
    reject_at(guarded({literal2,0,full,0xbf840002,gt2,pair0}),18);
    reject_at(guarded({literal2,0,gt2,pair0 ^ 0x8000}),16); // implicit VCC
    reject_at(guarded({literal2,0,0xbe850381,gt2,pair0 | 0x800000}),17); // scalar src0
    for (unsigned bit : {8u,17u,19u,20u,22u,25u,27u,28u,29u,30u,31u})
        reject(gt_load,18,1u << bit);
    reject(gt_load,17,(2u ^ 129u) << 9); // nonzero inline
    reject_at(guarded({0xbeea0381,0x7c08d4f9,pair0}),15); // VCC_LO threshold
    constexpr Word lt_vcc = 0x7c02d4f9, abs5 = 0x86260005, select_vcc = inputs | (106u << 18);
    const auto less = guarded({load_lo,offset,wait,lt_vcc,abs5,choose,select_vcc});
    if (!translate(less).contains("(rdna_compare((id & 0x7fffffffu), b4[0], 1u)) ? inst : id;"))
        throw std::runtime_error("lost pre-write low word in absolute comparison");
    reject_at(guarded({0xbeea0381,load_lo,offset,lt_vcc,abs5}),17);
    reject_at(guarded({load_lo,offset,wait | 0x100,lt_vcc,abs5}),17);
    reject_at(guarded({0xbeea0381,load_hi,offset,lt_vcc,abs5}),17); // pending pair destination
    reject_at(guarded({0xbeea0381,0x7d840a83,0xbeeb0381,lt_vcc,abs5}),17);
    reject_at(guarded({0xbeea0381,lt_vcc,abs5,lt_vcc,abs5}),17);
    reject_at(guarded({0xbeea0381,lt_vcc,abs5,0xbf860001,mov_id}),17); // varying
    for (Word half : {106u,107u}) {
        reject_at(guarded({0xbeea0381,0xbeeb0381,lt_vcc,abs5,0x7e0a0200 | half}),18);
        reject_at(guarded({0xbeea0381,lt_vcc,abs5,0xbe800380 | (half << 16),choose,select_vcc}),18);
    }
    for (unsigned bit = 8; bit < 32; ++bit)
        if (bit != 21) reject(less,18,1u << bit); // plain comparison already supported
    reject(less,18,5u ^ 30u);
    reject(guarded({0xbeea0381,0xbeeb0381,lt_vcc,abs5}),16,1u << 9);
    // A retired SGPR supplies the signed threshold. Overwrite it before
    // consuming VCC to distinguish a snapshot from a deferred scalar read.
    constexpr Word lt2 = 0x7c0204f9;
    const auto scalar_less = guarded({load2,offset,wait,lt2,abs5,0xbe820380,choose,select_vcc});
    if (!translate(scalar_less).contains("(rdna_compare((id & 0x7fffffffu), b4[0], 1u)) ? inst : id;"))
        throw std::runtime_error("lost ordered absolute comparison against retired SGPR");
    reject_at(guarded({lt2,abs5}),14);
    reject_at(guarded({literal2,0,load2,offset,lt2,abs5}),18);
    reject_at(guarded({load2,offset,wait | 0x100,lt2,abs5}),17);
    for (Word half : {106u,107u}) {
        reject_at(guarded({literal2,0,0xf4200006 | (half << 6),offset,lt2,abs5}),18);
        reject_at(guarded({literal2,0,0xbe800381 | (half << 16),lt2,abs5,0x7e0a0200 | half}),19);
        reject_at(guarded({literal2,0,lt2,abs5,0xbe800380 | (half << 16),choose,select_vcc}),19);
    }
    for (Word branch : {0xbf860001u,0xbf870001u})
        reject_at(guarded({literal2,0,lt2,abs5,branch,mov_id}),18);
    for (unsigned bit = 8; bit < 32; ++bit)
        if (bit != 21) reject(scalar_less,18,1u << bit);
    reject(scalar_less,17,(2u ^ 128u) << 9); // inline zero
    reject(scalar_less,18,5u ^ 30u); // undefined VGPR
    // Save the incoming EXEC, restore it, then select the saved pair or
    // zero. Only a proven full mask can authorize the second arm's load.
    constexpr Word saved_select = 0x85948018, in_place = 0x85948014;
    for (Word cmp : {full,empty}) {
        auto program = guarded({0xbe98247e,restore,cmp,0xbf800000,saved_select,
                                save,execz | 3,load,offset,wait,restore});
        if (decode(program).reads.size() != unsigned(cmp == full))
            throw std::runtime_error("saved EXEC select lost SCC");
    }
    constexpr Word lane3 = 0x7d840a83, copy_mask = 0xbe94046a;
    {
        constexpr Word invert = 0xbe983714, gt20 = pair0 | (20u << 8);
        constexpr Word set5 = 0x7e0a0281, branch = 0xbf840001;
        // abs(v5) > s2 into s20:21. An in-place save must read the
        // comparison first and leave the original EXEC in the pair.
        for (Word dst : {20u,24u}) {
            const auto source = translate(guarded({literal2,0x3f800000,gt2,gt20,
                0xbe803714 | (dst << 16),execz | 1,set5,0xbefe0400 | dst,
                choose,inputs | (dst << 18)}));
            if (!source.contains("uint r0 = 1u;") ||
                !source.contains("(!(rdna_compare((id & 0x7fffffffu), 1065353216u, 4u))) ? r0 : id;") ||
                !source.contains("(true) ? inst : r1;"))
                throw std::runtime_error("inverted comparison lost source or saved EXEC");
        }
        // Check both scalar outcomes after the restore. Only an empty
        // resulting EXEC can bypass a read with no descriptor.
        for (Word cmp : {full,empty}) {
            const auto source = translate(guarded({cmp,select_exec,invert,execz | 1,set5,restore,
                                                   branch,mov_id}));
            if (!source.contains(cmp == full ? "(false) ? r0 : id;" : "(true) ? r2 : r1;"))
                throw std::runtime_error("inverted save lost SCC");
        }
        const auto suffix = translate(guarded({lane3,copy_mask,invert,execz | 1,set5,
                                               0xbe860385,restore,consume}));
        if (!suffix.contains("= 5u;")) throw std::runtime_error("lost common scalar suffix");
        const auto bypass = decode(guarded({full,select_exec,invert,execz | 2,load ^ 6u,offset,restore}));
        if (!bypass.reads.empty()) throw std::runtime_error("EXECZ issued a skipped load");
        reject_at(guarded({empty,select_exec,invert,execz | 2,load ^ 6u,offset,restore}),18);
        reject_at(guarded({lane3,copy_mask,invert,execz | 2,load,offset,restore}),18);
        reject_at(guarded({full,lane3,copy_mask,invert,execz | 1,set5,restore,branch,mov_id}),21);
        // A nonzero raw offset binds an exact subspan. Reuse its four
        // words even after the original destination has been overwritten.
        constexpr Word prior = 0xf4080304, reload = 0xf4080104, at = offset | 32;
        constexpr Word use = 0x7e0a0204;
        auto replay = guarded({prior,at,wait,0xbe8c0381,lane3,copy_mask,invert,execz | 6,
                               set5,reload,at,set5,wait,use,restore});
        for (unsigned j = 0; j < 4; ++j) {
            replay[27] = use + j;
            const auto result = decode(replay);
            if (result.reads.size() != 1 || !result.reads[0].raw || result.reads[0].offset != 32 ||
                result.reads[0].bytes != 16 ||
                !result.source.contains("(!(3u == id)) ? b0[" + std::to_string(j) + "] : 0u;") ||
                !result.source.contains("uint r6 = r" + std::to_string(2+j) + ";") ||
                !result.source.contains("(!(3u == id)) ? r6 : id;"))
                throw std::runtime_error("wrong inverted descriptor result");
            auto early = replay;
            std::swap(early[26],early[27]);
            reject_at(early,26);
            auto escaped = replay;
            escaped.insert(escaped.begin()+29,use+j);
            reject_at(escaped,29);
        }
        // A pending x4 does not own s2. Feed the literal to v5 and
        // compare with the old vertex id on lanes outside the arm.
        constexpr Word use2 = 0x7e0a0202, bits = 0x80000001;
        auto literal_arm = guarded({prior,at,wait,0xbe820385,lane3,copy_mask,invert,execz | 6,
                                    reload,at,literal2,bits,use2,wait,restore});
        const auto split = decode(literal_arm);
        if (split.reads.size() != 1 || !split.source.contains("uint r0 = 2147483649u;") ||
            !split.source.contains("(!(3u == id)) ? r0 : id;"))
            throw std::runtime_error("lost private inverted literal");
        auto uniform = literal_arm;
        uniform[18] = empty;
        uniform[19] = select_exec;
        const auto all = translate(uniform);
        if (!all.contains("uint r0 = 2147483649u;") || !all.contains("(true) ? r0 : id;"))
            throw std::runtime_error("lost full inverted literal");
        uniform[18] = full;
        uniform.insert(uniform.begin()+29,use2);
        const auto none = translate(uniform);
        if (none.contains("2147483649u") || !none.contains("uint r0 = 5u;"))
            throw std::runtime_error("skipped literal replaced prior scalar");
        for (Word dst : {4u,5u,6u,7u,8u,9u,20u,21u,24u,25u,106u,107u}) {
            auto alias = literal_arm;
            alias[24] = 0xbe8003ff | (dst << 16);
            reject_at(alias,24);
        }
        auto early_literal = literal_arm;
        early_literal[26] = use;
        reject_at(early_literal,26);
        auto late_literal = literal_arm;
        std::rotate(late_literal.begin()+24,late_literal.begin()+27,late_literal.begin()+28);
        reject_at(late_literal,25);
        auto escaped_literal = literal_arm;
        escaped_literal.insert(escaped_literal.begin()+29,use2);
        reject_at(escaped_literal,29);
        auto inline_move = literal_arm;
        inline_move[24] = 0xbe820380;
        inline_move[25] = set5;
        reject_at(inline_move,24);
        auto second_literal = literal_arm;
        second_literal[21] += 2;
        second_literal.insert(second_literal.begin()+26,{literal2,0});
        reject_at(second_literal,26);
        // Seed both words before EXECZ. Observe each independently in v5
        // after the wait, or after the restore for a proven bypass.
        constexpr Word inline3 = 0xbe830380, use3 = use2 + 1;
        auto two_moves = guarded({prior,at,wait,0xbe820385,0xbe830387,lane3,copy_mask,invert,
                                  execz | 7,reload,at,literal2,bits,inline3,wait,use3,restore});
        for (auto [src,value] : std::initializer_list<std::pair<Word,Word>>{
                {128,0},{129,1},{192,64},{193,0xffffffffu},{208,0xfffffff0u}}) {
            for (Word consumer : {use2,use3}) {
                auto code = two_moves;
                code[27] = 0xbe830300 | src;
                code[29] = consumer;
                const auto expected = std::to_string(consumer == use2 ? bits : value) + "u;";
                const auto mixed = decode(code);
                if (mixed.reads.size() != 1 || !mixed.source.contains("uint r4 = " + expected) ||
                    !mixed.source.contains("(!(3u == id)) ? r4 : id;"))
                    throw std::runtime_error("wrong private scalar on mixed lanes");
                code[19] = empty;
                code[20] = select_exec;
                const auto all_lanes = translate(code);
                if (!all_lanes.contains("uint r4 = " + expected) ||
                    !all_lanes.contains("(true) ? r4 : id;"))
                    throw std::runtime_error("wrong private scalar on full EXEC");
                code[19] = full;
                code.insert(code.begin()+31,consumer);
                const auto skipped = translate(code);
                if (!skipped.contains(consumer == use2 ? "uint r0 = 5u;" : "uint r0 = 7u;"))
                    throw std::runtime_error("bypassed move killed prior scalar");
            }
        }
        auto conflict = ShaderRecompiler::RdnaInstructionDecoder{}.Decode(two_moves);
        for (auto& op : conflict.instructions)
            if (op.rawWords[0] == inline3) op.source0.value = 1;
        try {
            (void)archive_graphics::vertex_msl(conflict);
            throw std::runtime_error("accepted conflicting inline value");
        } catch (const std::runtime_error& e) {
            if (!std::string_view(e.what()).contains("at byte 108 ")) throw;
        }
        for (Word j = 0; j < 4; ++j) {
            auto retired = two_moves;
            retired[29] = use+j;
            const auto result = decode(retired);
            if (result.reads.size() != 1 || result.reads[0].offset != 32 ||
                !result.source.contains("uint r4 = r" + std::to_string(j) + ";"))
                throw std::runtime_error("scalar moves changed descriptor retirement");
        }
        for (Word dst : {2u,4u,5u,6u,7u,8u,9u,20u,21u,24u,25u,106u,107u}) {
            auto bad = two_moves;
            bad[27] = 0xbe800380 | (dst << 16);
            reject_at(bad,27);
        }
        for (Word source : {2u,3u,4u,8u,240u}) {
            auto bad = two_moves;
            bad[27] = 0xbe830300 | source;
            reject_at(bad,27);
        }
        for (Word consumer : {use2,use3,use,use+1,use+2,use+3}) {
            auto escape = two_moves;
            escape.insert(escape.begin()+31,consumer);
            reject_at(escape,31);
        }
        for (Word extra : {set5,wait,inline3}) {
            auto bad = two_moves;
            bad[22]++;
            bad.insert(bad.begin()+27,extra);
            reject_at(bad,28);
        }
        for (Word bad_wait : {use,use+1,use+2,use+3,wait | 0x100}) {
            auto bad = two_moves;
            bad[28] = bad_wait;
            reject_at(bad,28);
        }
        auto missing = two_moves;
        missing[28] = set5;
        reject_at(missing,30);
        // Seed s10 before the branch. The third move may replace it only
        // inside the arm, independently of the preceding s2 and s3 writes.
        constexpr Word movk = 0xb00a0000, use10 = 0x7e0a020a;
        auto three = guarded({prior,at,wait,0xbe820385,0xbe830387,0xbe8a0389,
                              lane3,copy_mask,invert,execz | 8,reload,at,literal2,bits,
                              inline3,movk,wait,use10,restore});
        for (auto [imm,value] : std::initializer_list<std::pair<Word,Word>>{
                {0,0},{1,1},{0x7fff,32767},{0x8000,0xffff8000u},{0xffff,0xffffffffu}}) {
            for (Word consumer : {use2,use3,use10}) {
                auto code = three;
                code[29] |= imm;
                code[31] = consumer;
                const Word written = consumer == use2 ? bits : consumer == use3 ? 0 : value;
                const auto expected = "uint r4 = " + std::to_string(written) + "u;";
                const auto mixed = decode(code);
                if (mixed.reads.size() != 1 || !mixed.source.contains(expected) ||
                    !mixed.source.contains("(!(3u == id)) ? r4 : id;"))
                    throw std::runtime_error("wrong mixed EXEC scalar after movk");
                code[20] = empty;
                code[21] = select_exec;
                const auto active = translate(code);
                if (!active.contains(expected) || !active.contains("(true) ? r4 : id;"))
                    throw std::runtime_error("wrong full EXEC scalar after movk");
                code[20] = full;
                code.insert(code.begin()+33,consumer);
                const Word old = consumer == use2 ? 5 : consumer == use3 ? 7 : 9;
                if (!translate(code).contains("uint r0 = " + std::to_string(old) + "u;"))
                    throw std::runtime_error("skipped movk sequence changed scalar state");
            }
        }
        for (unsigned change = 0; change < 7; ++change) {
            auto program = ShaderRecompiler::RdnaInstructionDecoder{}.Decode(three);
            for (auto& op : program.instructions) {
                if (op.rawWords[0] != movk) continue;
                switch (change) {
                case 0: op.source0.value = 1; break;
                case 1: op.source0.signedVal = -1; break;
                case 2: op.rawWords[0] ^= 1u << 23; break;
                case 3: op.destination.reg = 11; break;
                case 4: op.wordCount = 2; break;
                case 5: op.sourceCount = 0; break;
                case 6: op.opcodeId = 1; break;
                }
            }
            try {
                (void)archive_graphics::vertex_msl(program);
                throw std::runtime_error("accepted conflicting movk decode");
            } catch (const std::runtime_error& e) {
                if (!std::string_view(e.what()).contains("at byte 116 ")) throw;
            }
        }
        for (Word dst : {2u,3u,4u,5u,6u,7u,8u,9u,20u,21u,24u,25u,106u,107u}) {
            auto bad = three;
            bad[29] = 0xb0000000 | (dst << 16);
            reject_at(bad,29);
        }
        for (Word consumer : {use2,use3,use10,use,use+1,use+2,use+3}) {
            auto escape = three;
            escape.insert(escape.begin()+33,consumer);
            reject_at(escape,33);
        }
        for (Word extra : {set5,wait,movk}) {
            auto bad = three;
            bad[23]++;
            bad.insert(bad.begin()+29,extra);
            reject_at(bad,30);
        }
        for (unsigned index : {26u,28u}) {
            auto bad = three;
            bad[index] = movk;
            if (index == 26) bad[27] = set5;
            reject_at(bad,index);
        }
        for (Word early : {use,use+1,use+2,use+3,wait | 0x100}) {
            auto bad = three;
            bad[30] = early;
            reject_at(bad,30);
        }
        auto movk_no_wait = three;
        movk_no_wait[30] = set5;
        reject_at(movk_no_wait,32);
        reject(three,32,2);
        // Replace a stale s11 next to the signed move in s10. Direct
        // lowering is lane-wise, so probe the last lane of each wave size.
        constexpr Word use11 = 0x7e0a020b;
        auto four = three;
        four[19] = 0xbe8b0389;
        four[23]++;
        four.insert(four.begin()+30,bfm(11,12,12));
        four[32] = use11;
        for (Word wave : {32u,64u}) for (auto [width,start] : {
                std::pair{0u,7u},{12u,12u},{1u,31u},{31u,0u},{32u,1u},{33u,32u},
                {31u,29u},{64u,63u},{65u,80u}}) {
            auto code = four;
            code[20] = (lane3 & ~255u) | (128 + wave - 1);
            code[30] = bfm(11,width,start);
            // Inline codes 193 and 208 represent -1 and -16.
            const Word length = width == 65 ? 31 : width % 32;
            const Word first = start == 80 ? 16 : start % 32;
            Word value = 0;
            for (Word bit = first; bit < 32 && bit < first + length; ++bit)
                value |= 1u << bit;
            const auto expected = "uint r4 = " + std::to_string(value) + "u;";
            const auto mixed = decode(code);
            if (mixed.reads.size() != 1 || !mixed.source.contains(expected) ||
                !mixed.source.contains("(!(" + std::to_string(wave-1) + "u == id)) ? r4 : id;"))
                throw std::runtime_error("incorrect private BFM on mixed EXEC");
            code[20] = empty;
            code[21] = select_exec;
            const auto active = translate(code);
            if (!active.contains(expected) || !active.contains("(true) ? r4 : id;"))
                throw std::runtime_error("incorrect private BFM on full EXEC");
            code[20] = full;
            code.insert(code.begin()+34,use11);
            if (!translate(code).contains("uint r0 = 9u;"))
                throw std::runtime_error("skipped BFM replaced prior scalar");
        }
        for (Word j = 0; j < 4; ++j) {
            auto retired = four;
            retired[32] = use+j;
            const auto result = decode(retired);
            if (result.reads.size() != 1 || result.reads[0].offset != 32 ||
                !result.source.contains("uint r4 = r" + std::to_string(j) + ";"))
                throw std::runtime_error("BFM changed descriptor retirement");
            retired[31] = use+j;
            reject_at(retired,31);
        }
        for (Word dst : {2u,3u,4u,5u,6u,7u,8u,9u,10u,20u,21u,24u,25u,106u,107u}) {
            auto bad = four;
            bad[30] = bfm(dst,1,2);
            reject_at(bad,30);
        }
        for (Word src : {2u,4u,10u,11u,240u}) for (Word shift : {0u,8u}) {
            auto bad = four;
            bad[30] = (bad[30] & ~(255u << shift)) | (src << shift);
            reject_at(bad,30);
        }
        for (unsigned change = 0; change < 9; ++change) {
            auto program = ShaderRecompiler::RdnaInstructionDecoder{}.Decode(four);
            for (auto& op : program.instructions) {
                if (op.rawWords[0] != four[30]) continue;
                switch (change) {
                case 0: op.source0.value += 32; break;
                case 1: op.source1.signedVal = 0; break;
                case 2: op.rawWords[0] ^= 1u << 23; break;
                case 3: op.destination.reg = 12; break;
                case 4: op.wordCount = 2; break;
                case 5: op.sourceCount = 1; break;
                case 6: op.opcodeId = 0; break;
                case 7: op.rawWords[0] ^= 1; break;
                case 8: op.rawWords[0] ^= 256; break;
                }
            }
            try {
                (void)archive_graphics::vertex_msl(program);
                throw std::runtime_error("accepted conflicting BFM decode");
            } catch (const std::runtime_error& e) {
                if (!std::string_view(e.what()).contains("at byte 120 ")) throw;
            }
        }
        // A retired descriptor is not a binding for its child. Supply
        // eight mandatory words at byte 64 and borrow the last four.
        constexpr Word child = 0xf42c0806, payload = 0xf4280402, use16 = 0x7e0a0210;
        auto uncovered = four;
        uncovered[23] += 3;
        uncovered.insert(uncovered.begin()+32,{payload,offset | 80,wait});
        uncovered[35] = use16;
        reject_at(uncovered,32);
        auto covered = uncovered;
        covered.insert(covered.begin()+17,{child,offset | 64,wait});
        for (Word wave : {32u,64u}) for (Word j = 0; j < 4; ++j) {
            auto code = covered;
            code[23] = (lane3 & ~255u) | (128 + wave - 1);
            code[38] = use16+j;
            const auto result = decode(code);
            const auto condition = "(!(" + std::to_string(wave-1) + "u == id))";
            if (result.reads.size() != 2 || result.reads[1].parent != 0 ||
                result.reads[1].offset != 64 || result.reads[1].bytes != 32 ||
                !result.source.contains(condition + " ? b1[" + std::to_string(4+j) + "] : 0u;") ||
                !result.source.contains("uint r8 = r" + std::to_string(4+j) + ";") ||
                !result.source.contains(condition + " ? r8 : id;"))
                throw std::runtime_error("incorrect inverted scalar payload");
            auto early = code;
            std::swap(early[37],early[38]);
            reject_at(early,37);
            auto escape = code;
            escape.insert(escape.begin()+40,use16+j);
            reject_at(escape,40);
            code[23] = empty;
            code[24] = select_exec;
            if (!translate(code).contains("(true) ? r8 : id;"))
                throw std::runtime_error("lost active payload");
        }
        auto skipped = uncovered;
        skipped[20] = full;
        skipped[21] = select_exec;
        if (decode(skipped).reads.size() != 1)
            throw std::runtime_error("skipped payload acquired a binding");
        for (Word dst : {0u,4u,8u,20u,24u}) {
            auto alias = covered;
            alias[35] = 0xf4280002 | dst << 6;
            reject_at(alias,35);
        }
        reject(covered,39,2); // wrong restore
        for (Word change : {1u,4u,32u,1u << 25}) {
            auto bad = covered;
            bad[36] ^= change;
            reject_at(bad,35);
        }
        // Equal offsets through a different parent do not authorize reuse.
        auto other_parent = covered;
        other_parent.insert(other_parent.begin()+17,{prior,offset | 48,wait});
        reject_at(other_parent,38);
        auto common = covered;
        common.insert(common.begin()+39,{prior,at});
        common.insert(common.begin()+42,wait);
        if (decode(common).reads.size() != 3)
            throw std::runtime_error("lost common load before restore");
        auto payload_no_wait = covered;
        payload_no_wait[37] = payload_no_wait[38] = set5;
        reject_at(payload_no_wait,39);
        auto stale = covered;
        stale[35] ^= 4;
        reject_at(stale,35);
        auto pending_descriptor = covered;
        pending_descriptor[34] = set5;
        reject_at(pending_descriptor,35);
        for (Word consumer : {use2,use3,use10,use11,use,use+1,use+2,use+3}) {
            auto escape = four;
            escape.insert(escape.begin()+34,consumer);
            reject_at(escape,34);
        }
        for (Word extra : {set5,wait,four[30]}) {
            auto bad = four;
            bad[23]++;
            bad.insert(bad.begin()+30,extra);
            reject_at(bad,31);
        }
        auto premature = four;
        premature[29] = four[30];
        reject_at(premature,29);
        reject(four,31,0x100);
        reject(four,33,2);
        auto overwrite = four;
        overwrite.insert(overwrite.begin()+34,{0xbe8b0385,use11});
        if (!translate(overwrite).contains("uint r6 = 5u;"))
            throw std::runtime_error("private mask survived overwrite");
        auto active = replay;
        active[18] = empty;
        active[19] = select_exec;
        if (decode(active).reads.size() != 1) throw std::runtime_error("duplicate descriptor");
        active[18] = full;
        active[23] = reload ^ 6u;
        if (decode(active).reads.size() != 1) throw std::runtime_error("issued bypassed descriptor");
        for (auto [index,value] : std::initializer_list<std::pair<unsigned,Word>>{
                {14,prior ^ 0xc0000u}, {14,prior ^ 0x200000u}, {15,at+4},
                {17,0xbe880381}, {17,0xbe890381}, {23,reload ^ 1u},
                {23,0xf4080604}, {23,0xf4080204}, {24,at+4}}) {
            auto bad = replay;
            bad[index] = value;
            reject_at(bad,23);
        }
        auto pending_read = replay;
        pending_read[16] = set5;
        pending_read[17] = set5;
        reject_at(pending_read,23);
        auto no_wait = replay;
        no_wait[26] = no_wait[27] = set5;
        reject_at(no_wait,28);
        no_wait[26] = wait | 0x100;
        reject_at(no_wait,26);
        reject_at(guarded({invert,execz | 1,set5,restore}),14);
        for (Word half : {0u,1u}) {
            const Word write = 0xbe800381 | (half << 16);
            reject_at(guarded({lane3,copy_mask,write | (20u << 16),invert,execz | 1,set5,restore}),17);
            reject_at(guarded({lane3,copy_mask,invert,execz | 1,write | (24u << 16),restore}),18);
            const Word pending = 0xf4200006 | ((24u+half) << 6);
            reject_at(guarded({lane3,copy_mask,pending,offset,invert,execz | 1,set5,restore}),18);
            reject_at(guarded({lane3,copy_mask,invert,execz | 1,set5,write | (24u << 16),restore}),17);
        }
        for (Word invalid : {invert | 1u,invert | (1u << 16),0xbeea3714u})
            reject_at(guarded({lane3,copy_mask,invalid,execz | 1,set5,restore}),16);
        reject_at(guarded({lane3,copy_mask,invert,set5,restore}),16);
        reject_at(guarded({lane3,copy_mask,invert,execz | 1,set5,restore ^ 2u}),17);
        reject_at(guarded({full,select_exec,invert,execz | 1,load,offset,restore}),17);
        reject_at(guarded({lane3,copy_mask,invert,execz | 0xffff,set5,restore}),17);
        reject_at(guarded({lane3,copy_mask,invert,execz | 2,restore,set5,restore}),18);
    }
    // A whole-wave SCC branch leaves EXEC intact. The new VCC must
    // select only matching lanes, and the skipped arm keeps the old id.
    constexpr Word intersect = 0x87ea147e, reverse = 0x87ea7e14, scc0 = 0xbf840000;
    {
        constexpr Word clear_hi = 0xbeeb0380, from_hi = 0x7e0a026b;
        for (Word cmp : {full,empty}) {
            const auto result = decode(guarded({cmp,scc0 | 2,clear_hi,from_hi}));
            if (!result.reads.empty() || !result.source.contains("uint r0 = 0u;") ||
                !result.source.contains(cmp == full ? "(0u == 0u) ? r0 : id;" : "(0u == 1u) ? r0 : id;"))
                throw std::runtime_error("guarded VCC high clear escaped its arm");
            // The alternate sees the incoming predicate, never the cleared scalar.
            const auto alternate = translate(guarded({cmp,0x85ea807e,0xbf860003,
                clear_hi,from_hi,0xbf820002,choose,select_vcc}));
            if (!alternate.contains(cmp == full ? "(true) ? inst : id;" : "(false) ? inst : id;") ||
                !alternate.contains(cmp == full ? "(!(true)) ? r1 : r0;" : "(!(false)) ? r1 : r0;"))
                throw std::runtime_error("guarded VCC clear changed the alternate");
        }
        for (Word half : {106u,107u})
            reject_at(guarded({0xbeea0381,0xbeeb0381,full,scc0 | 1,clear_hi,0x7e0a0200 | half}),19);
        reject_at(guarded({full,0x85ea807e,0xbf860002,clear_hi,0xbf820001,from_hi}),19);
        reject_at(guarded({full,0x85ea807e,scc0 | 1,clear_hi,0xbf860001,mov_id}),18);
        reject_at(guarded({load_hi,offset,full,scc0 | 1,clear_hi,wait}),18);
        reject_at(guarded({full,scc0 | 2,scc0 | 1,clear_hi}),17);
        reject_at(guarded({full,scc0 | 4,clear_hi,load ^ 6u,offset,wait}),17);
        reject_at(guarded({full,scc0 | 1,0xbeeb0308}),16); // no speculative user word
    }
    {
        constexpr Word copy = 0xbe96047e, cmpx = 0x7d220a6b, back = 0xbefe0416;
        constexpr Word clear = 0xbeeb0380, seven = 0x7e0a0287;
        // Inner signed comparison selects against the incoming vertex ID.
        // The enclosing whole-wave branch independently selects that result.
        for (Word cmp : {full,empty}) {
            auto nested = guarded({cmp,scc0 | 6,clear,copy,cmpx,execz | 1,seven,back});
            const auto stage = decode(nested);
            if (!stage.reads.empty() || !stage.source.contains("uint r0 = 7u;") ||
                !stage.source.contains("r1 = (as_type<int>(0u) < as_type<int>(id)) ? r0 : id;") ||
                !stage.source.contains(cmp == full ? "(0u == 0u) ? r1 : id;" : "(0u == 1u) ? r1 : id;"))
                throw std::runtime_error("local EXEC restore lost a branch condition");
            reject(nested,17,1u << 16); // unaligned save
            reject(nested,17,2); // not EXEC
            reject(nested,18,1); // not the proven high word
            reject(nested,19,1); // wrong target
            reject(nested,21,2); // different restore pair
            reject(nested,15,6 ^ 5); // outer edge lands on inner restore
        }
        const auto vote = translate(guarded({full,0x85ea807e,0xbf860006,clear,copy,cmpx,execz | 1,seven,back}));
        if (!vote.contains("(true) ? r1 : id;")) throw std::runtime_error("lost outer VCC vote");
        for (Word half : {22u,23u}) {
            const Word init = 0xbe800381 | (half << 16), use = 0x7e0a0200 | half;
            reject_at(guarded({init,full,scc0 | 6,clear,copy,cmpx,execz | 1,seven,back,use}),23);
            reject_at(guarded({init,full,scc0 | 6,clear,copy,cmpx,execz | 1,use,back}),21);
            reject_at(guarded({0xf4200006u | (half << 6),offset,full,scc0 | 6,
                               clear,copy,cmpx,execz | 1,seven,back,wait}),19);
            reject_at(guarded({full,scc0 | 6,clear,copy,cmpx,execz | 1,init,back}),20);
        }
        reject_at(guarded({full,scc0 | 5,copy,cmpx,execz | 1,seven,back}),16); // undefined high word
        reject_at(guarded({clear,lane3,full,scc0 | 5,copy,cmpx,execz | 1,seven,back}),18);
        // Neither half of the incoming s12:15 descriptor can survive a
        // conditional EXEC save. A disjoint descriptor retains its slot.
        auto alias = guarded({full,scc0 | 6,clear,0xbe8c047e,cmpx,execz | 1,seven,0xbefe040c,
                              load,offset,wait});
        reject_at(alias,22);
        alias[17] = 0xbe8e047e;
        alias[21] = 0xbefe040e;
        reject_at(alias,22);
        alias[22] = load ^ 2u;
        const auto other = decode(alias);
        if (other.reads.size() != 1 || other.reads[0].sgpr != 0 || other.reads[0].slot != 0)
            throw std::runtime_error("local EXEC save changed an independent descriptor");
        reject_at(guarded({full,scc0 | 8,clear,copy,cmpx,execz | 3,load,offset,wait,back}),20);
        reject_at(guarded({full,scc0 | 6,clear,copy,cmpx,execz | 1,0xbf82fffd,back}),20);
        reject_at(guarded({copy,full,scc0 | 6,clear,copy,cmpx,execz | 1,seven,back,back}),23);

        constexpr Word mul = 0x936a6b04, use_lo = 0x7e0a026a;
        auto local = guarded({load,offset+8,wait,full,scc0 | 7,clear,copy,cmpx,
                              execz | 2,mul,use_lo,back,select_word});
        const auto result = decode(local);
        if (result.reads.size() != 1 || result.reads[0].sgpr != 4 || result.reads[0].slot != 4 ||
            result.reads[0].offset != 8 || result.reads[0].bytes != 8 ||
            !result.source.contains("r0 = ((0u == 0u) && (as_type<int>(0u) < as_type<int>(id))) ? b4[2] * 0u : 0u;") ||
            !result.source.contains("r1 = r0;") || !result.source.contains("(0u == 0u) ? 2u : 1u"))
            throw std::runtime_error("local product lost its operands, guard or SCC");
        try {
            (void)archive_graphics::bind(result.reads,{},{});
            throw std::runtime_error("accepted missing scalar product binding");
        } catch (const ps5::gpu::Error& e) {
            if (std::string_view(e.reason) != "invalid_scalar_descriptor_slot") throw;
        }
        // A nonzero signed high word and the second DWORD of the load.
        for (Word cmp : {full,empty}) {
            const auto src = translate(guarded({load,offset,wait,0xbeeb03c1,cmp,scc0 | 6,
                copy,cmpx,execz | 2,mul+1,use_lo,back}));
            const std::string active = cmp == full ? "((0u == 0u)" : "((0u == 1u)";
            if (!src.contains(active + " && (as_type<int>(4294967295u) < as_type<int>(id))) ? b4[1] * 4294967295u : 0u;"))
                throw std::runtime_error("incorrect signed product guard");
        }
        auto partial = local;
        partial[16] |= 0x100;
        reject_at(partial,23);
        reject(local,23,1u << 16); // clobber comparison operand
        reject(local,23,1u << 8); // wrong multiplier
        reject(local,23,4 ^ 8); // unbound user word
        reject(local,24,use_lo ^ 0x816b816bu); // SCC cannot reach select_word
        reject(local,24,use_lo ^ 0xbf82fffcu); // unbounded back edge
        reject(local,26,select_word ^ use_lo); // after both joins
        reject_at(guarded({load,offset,wait,full,scc0 | 8,clear,copy,cmpx,
                           execz | 2,mul,use_lo,back,use_lo}),26); // after inner join
        reject_at(guarded({load,offset,wait,0xbe840381,full,scc0 | 7,clear,copy,cmpx,
                           execz | 2,mul,use_lo,back}),24); // overwritten load
        reject_at(guarded({load,offset,wait,load_lo,offset,full,scc0 | 7,clear,copy,cmpx,
                           execz | 2,mul,use_lo,back,wait}),25); // pending destination

        constexpr Word step = 0x816b816b, use_hi = 0x7e0a026b;
        for (Word cmp : {full,empty}) {
            for (Word use : {use_lo,use_hi}) {
                auto body = guarded({load,offset,wait,cmp,scc0 | 8,clear,copy,cmpx,
                                     execz | 3,mul,step,use,back});
                const auto stage = decode(body);
                if (stage.reads.size() != 1 || !stage.source.contains("? b4[0] * 0u : 0u;") ||
                    !stage.source.contains(use == use_hi ? "r1 = 1u;" : "r1 = r0;") ||
                    !stage.source.contains("r2 = (as_type<int>(0u) < as_type<int>(id)) ? r1 : id;") ||
                    !stage.source.contains(cmp == full ? "(0u == 0u) ? r2 : id;" : "(0u == 1u) ? r2 : id;"))
                    throw std::runtime_error("local increment changed the product or incoming EXEC");
                reject(body,24,3); // increment by two
                reject(body,24,1u << 8); // wrong source
                reject(body,25,use ^ step); // second step
                reject(body,25,use ^ 0xbf82fffbu); // back to CMPX
                reject(body,25,use ^ wait);
                reject(body,26,2);
            }
        }
        for (Word initial : {1u,0x7fffffffu,0xffffffffu})
            reject_at(guarded({load,offset,wait,0xbeeb03ff,initial,full,scc0 | 7,copy,cmpx,
                               execz | 3,mul,step,use_hi,back}),25);
        for (Word escape : {use_hi,use_lo,select_word}) {
            reject_at(guarded({load,offset,wait,full,scc0 | 8,clear,copy,cmpx,
                               execz | 3,mul,step,use_hi,back,escape}),27);
        }
        reject_at(guarded({load,offset,wait,full,scc0 | 9,clear,copy,cmpx,
                           execz | 4,mul,step,load,offset,back}),25);
        reject_at(guarded({full,scc0 | 6,clear,copy,cmpx,execz | 1,step,back}),20);
    }
    for (Word op : {intersect, reverse}) {
        for (Word cmp : {full, empty}) {
            const auto src = translate(guarded({lane3,copy_mask,cmp,scc0 | 3,op,choose,select_vcc}));
            const auto join = src.find("uint r1 = (");
            unsigned x, y;
            int end = 0;
            if (!src.contains(op == intersect ? "bool mask72 = (true) && (3u == id);" :
                                                "bool mask72 = (3u == id) && (true);") ||
                !src.contains("uint r0 = (mask72) ? inst : id;") || join == std::string::npos ||
                std::sscanf(src.c_str()+join,"uint r1 = (%uu == %uu) ? r0 : id;%n",&x,&y,&end) != 2 || !end)
                throw std::runtime_error("incorrect guarded intersection");
            for (uint64_t exec : {0ull, 0x55ull, 0xaaull, 0xffffffffull, ~0ull}) {
                uint64_t selected = 0;
                for (unsigned n = 0; n < 64; ++n)
                    if (x == y && n == 3) selected |= exec & (uint64_t{1} << n);
                if (selected != (cmp == full ? exec & 8u : 0u))
                    throw std::runtime_error("incorrect active lanes");
            }
        }
    }
    // Uniform empty and full pairs can drive either wave vote inside
    // the arm. Neither vote may reuse the outer comparison at the join.
    for (Word branch : {scc0 | 1,0xbf860001u}) {
        for (Word cmp : {empty,full}) {
            const auto src = translate(guarded({cmp,select_exec,full,scc0 | 3,intersect,branch,mov_id}));
            if (!src.contains(cmp == full ? "bool mask72 = (true) && (true);" :
                                            "bool mask72 = (true) && (false);") ||
                !src.contains("(mask72) ? r0 : id;"))
                throw std::runtime_error("wrong intersection vote");
        }
        reject_at(guarded({full,select_exec,full,scc0 | 1,intersect,branch,mov_id}),19);
        reject_at(guarded({lane3,copy_mask,full,scc0 | 3,intersect,branch,mov_id}),19);
    }
    // The alternate reads incoming VCC, never the first arm's result.
    for (Word cmp : {empty,full}) {
        const auto src = translate(guarded({lane3,copy_mask,cmp,0x85ea807e,0xbf860004,
            intersect,choose,select_vcc,0xbf820002,choose,select_vcc}));
        if (!src.contains("uint r0 = (mask76) ? inst : id;") ||
            !src.contains(cmp == full ? "uint r1 = (true) ? inst : id;" : "uint r1 = (false) ? inst : id;") ||
            !src.contains(cmp == full ? "(!(true)) ? r1 : r0;" : "(!(false)) ? r1 : r0;"))
            throw std::runtime_error("alternate inherited the wrong predicate");
    }
    // The compare snapshots its scalar input before replacing the pair.
    const auto snapshot = translate(guarded({0xbe940381,neq20,pair20,full,scc0 | 3,
                                             intersect,0xbf860001,mov_id}));
    if (!snapshot.contains("bool mask76 = (true) && (rdna_compare(0u, 1u, 13u));") ||
        !snapshot.contains("(mask76) ? r0 : id;"))
        throw std::runtime_error("lost scalar comparison at intersection");
    reject_at(guarded({full,scc0 | 1,intersect}),16);
    reject_at(guarded({lane3,copy_mask,full,scc0 | 1,intersect | 0x100}),18);
    reject_at(guarded({lane3,copy_mask,full,scc0 | 1,intersect,choose,select_vcc}),19);
    reject_at(guarded({lane3,copy_mask,save,execz | 1,intersect,restore}),18);
    reject_at(guarded({0xbeea247e,execz | 1,intersect,0xbefe046a}),16);
    for (Word half : {20u,21u}) {
        const Word write = 0xbe800380 | (half << 16);
        const Word issue = 0xf4200006 | (half << 6);
        reject_at(guarded({lane3,copy_mask,write,full,scc0 | 1,intersect}),19);
        reject_at(guarded({lane3,copy_mask,issue,offset,full,scc0 | 1,intersect,wait}),20);
        reject_at(guarded({lane3,copy_mask,issue,offset,wait,full,scc0 | 1,intersect}),21);
    }
    for (Word issue : {load_lo,load_hi})
        reject_at(guarded({lane3,copy_mask,issue,offset,full,scc0 | 1,intersect,wait}),20);
    // Select a varying predicate in place. The scalar comparison and
    // lane comparison must both survive subsequent SCC and VCC writes.
    for (Word lhs : {0u,2u}) {
        auto text = translate(guarded({lane3,copy_mask,0xbf088180 | lhs,0x7e000000,
                                       in_place,empty,0xbeea0380,choose,inputs | (20u << 18)}));
        const auto at = text.find("uint r0 = ");
        unsigned x,y,lane;
        int end = 0;
        if (at == std::string::npos ||
            std::sscanf(text.c_str()+at,"uint r0 = ((%uu > %uu) && (%uu == id)) ? inst : id;%n",
                        &x,&y,&lane,&end) != 3 || !end)
            throw std::runtime_error("incorrect pair predicate routing");
        uint64_t active = 0;
        for (unsigned id = 0; id < 64; ++id)
            if (x > y && lane == id) active |= uint64_t{1} << id;
        if (active != (lhs ? 8u : 0u)) throw std::runtime_error("wrong selected lanes");
    }
    for (Word half : {20u,21u}) {
        const Word write = 0xbe800380 | (half << 16);
        reject_at(guarded({lane3,copy_mask,full,write,in_place}),18);
        reject_at(guarded({lane3,copy_mask,full,in_place,write,choose,inputs | (20u << 18)}),19);
        reject_at(guarded({lane3,copy_mask,full,in_place,0x7e0a0200 | half}),18);
    }
    reject_at(guarded({lane3,copy_mask,in_place}),16); // no SCC
    reject_at(guarded({full,in_place}),15); // unknown pair
    reject_at(guarded({0xbe940381,0xbe950380,full,in_place}),17); // scalar words
    reject_at(guarded({lane3,copy_mask,full,in_place | 0x100}),17); // inline one
    reject_at(guarded({lane3,copy_mask,full,in_place | 1}),17); // odd source
    reject_at(guarded({lane3,copy_mask,full,in_place,save,execz | 3,load,offset,wait,restore}),20);
    // Explicit SDWA destination. Replacing VCC_LO before the select must
    // not change the saved predicate. VCC_HI need never be defined.
    constexpr Word select20 = inputs | (20u << 18);
    for (Word bits : {0u,0x80000000u,1u,0xbf800000u,0x7f800000u,0xff800000u,
                      0x7fc00000u,0xff800001u}) {
        const auto src = translate(guarded({0xbeea03ff,bits,neq_vcc,pair20,
                                            0xbeea0380,choose,select20}));
        const auto expected = "(rdna_compare(0u, " + std::to_string(bits) + "u, 13u)) ? inst : id;";
        if (!src.contains(expected) ||
            archive_graphics::scalar_zero_f32(bits) != (std::bit_cast<float>(bits) == 0.0f))
            throw std::runtime_error("wrong saved VCC low inequality");
    }
    const auto retired_neq = guarded({load_lo,offset,wait,neq_vcc,pair20,choose,select20});
    if (!translate(retired_neq).contains("(rdna_compare(0u, b4[0], 13u)) ? inst : id;"))
        throw std::runtime_error("lost retired VCC low word");
    reject_at(guarded({neq_vcc,pair20}),14);
    reject_at(guarded({0xbeea0381,load_lo,offset,neq_vcc,pair20}),17);
    reject_at(guarded({load_lo,offset,wait | 0x100,neq_vcc,pair20}),17);
    reject_at(guarded({0xbeea0381,0x7d840a83,neq_vcc,pair20}),16);
    reject_at(guarded({0xbeea0381,neq_vcc,pair20,choose,select_vcc}),17);
    for (Word half : {20u,21u}) {
        const Word issue = 0xf4200000 | (half << 6) | 6u;
        reject_at(guarded({0xbeea0381,issue,offset,neq_vcc,pair20}),17);
        reject_at(guarded({0xbeea0381,neq_vcc,pair20,0xbe800380 | (half << 16),
                           choose,select20}),18);
        reject_at(guarded({0xbeea0381,0xbe800381 | (half << 16),neq_vcc,pair20,
                           0x7e0a0200 | half}),18);
    }
    for (Word dst : {0u,21u,102u})
        reject_at(guarded({0xbeea0381,neq_vcc,0x86868080u | (dst << 8)}),15);
    for (unsigned bit = 16; bit < 32; ++bit) reject(retired_neq,18,1u << bit);
    reject(retired_neq,18,1u); // nonzero inline operand
    reject(retired_neq,18,1u << 15); // implicit with nonzero destination field
    reject_at(guarded({0xbeeb0381,neq_vcc | (1u << 9),pair20}),15);
    for (Word bits : {0u,0x80000000u,0x7fc00000u,0xbf800000u,1u}) {
        const auto expected = "(rdna_compare(0u, " + std::to_string(bits) + "u, 13u)) ? inst : id;";
        for (Word dst : {20u,106u}) {
            const auto src = translate(guarded({0xbe8003ff | (dst << 16),bits,
                dst == 20 ? neq20 : neq_vcc,dst == 20 ? pair20 : 0x86860080u,
                choose,inputs | (dst << 18)}));
            if (!src.contains(expected)) throw std::runtime_error("lost pre-write comparison word");
        }
    }
    for (Word half : {20u,21u})
        reject_at(guarded({0xbe940381,neq20,pair20,0xbe800380 | (half << 16),
                           choose,inputs | (20u << 18)}),18);
    reject_at(guarded({0xbe940381,neq20,pair20,neq20,pair20}),17);
    reject_at(guarded({0x7d840a83,neq_vcc,0x86860080}),15);
    reject_at(guarded({0xbe940381,0x7d840a83,neq20,pair20,0xbf870001,mov_id}),18);
    for (Word bit : {8u,17u,21u,23u,25u,28u,31u})
        reject(guarded({0xbe940381,neq20,pair20}),16,1u << bit);
    auto arm = guarded({0xbe860381, full, select_exec, save, execz | 4,
                        load, offset, wait, move, restore, consume});
    auto taken = decode(arm);
    if (taken.reads.size() != 1 || taken.reads.front().bytes != 8 ||
        !taken.source.contains("= b4[1];"))
        throw std::runtime_error("guarded scalar result lost");
    reject(arm, 21, 0x100); // partial LGKM wait before move
    reject(arm, 19, (4u ^ 24u) << 6); // load destroys saved EXEC
    reject(arm, 22, (6u ^ 25u) << 16); // move destroys saved EXEC high word
    reject(arm, 23, 2); // mismatched restore
    arm[19] = load ^ 6u; // absent descriptor at s0
    reject_at(arm, 19);
    arm[15] = empty;
    auto skipped = decode(arm);
    if (!skipped.reads.empty() || !skipped.source.contains("= 1u;"))
        throw std::runtime_error("skipped scalar arm changed state");
    {
        constexpr Word flip = 0x8afe7e18, split = 0x7c020a80, save_vcc = 0xbe98246a;
        constexpr Word from4 = 0x7e0a0204, from5 = 0x7e0a0305, invalid = load ^ 6u;
        // Empty sides need neither a descriptor nor a definition of v30.
        for (bool first : {false,true}) {
            auto selected = guarded({first ? full : empty,select_exec,save,execz | 4,
                first ? load : invalid,offset,wait,first ? from4 : 0x7e0a031eu,
                flip,execz | 4,first ? invalid : load,offset,wait,
                first ? 0x7e0a031eu : from4,restore,from4});
            const auto result = decode(selected);
            if (result.reads.size() != 1 || !result.source.contains("= b4[0];"))
                throw std::runtime_error("incorrect EXEC arm selection");
            reject(selected,14,0x100);
            reject(selected,first ? 20 : 26,0x100);
            reject(selected,first ? 18 : 24,(4u ^ 24u) << 6);
            reject(selected,first ? 27 : 21,0x7e0a031eu ^ 0xbf820001u); // escape on skipped edge
        }
        // Both paths define v10. The second reads incoming v5, even after
        // the first replaces it. Only the final join may select v10.
        auto lanes = guarded({split,save_vcc,execz | 2,0x7e0a0281,0x7e140305,
                              flip,execz | 1,0x7e140305,restore,0x7e0a030a});
        const auto joined = translate(lanes);
        if (!joined.contains("r1 = r0;") || !joined.contains("r2 = id;") ||
            !joined.contains("(!(rdna_compare(0u, id, 1u))) ? r2 : r1;"))
            throw std::runtime_error("incorrect complementary VGPR join");
        reject(lanes,15,2u << 16); // wrong save
        reject(lanes,16,1); // wrong first target
        reject(lanes,19,2); // wrong complement source
        reject(lanes,19,1u << 8); // wrong EXEC operand
        reject(lanes,20,1); // wrong second target
        reject(lanes,21,0x7e140305 ^ 0xbf820001); // escaping branch
        reject(lanes,22,2); // wrong restore
        reject(lanes,21,0x7e140305 ^ from5); // v10 undefined on second side
        reject(lanes,21,0x7e140305 ^ 0x7e14030a); // first side cannot supply v10
        for (Word half : {24u,25u})
            reject(lanes,17,0x7e0a0281 ^ (0xbe800381 | (half << 16)));
        // An explicit compare pair belongs only to its executing arm.
        constexpr Word ge = 0x7c0de4f9, ge20 = 0x86869404;
        auto local_mask = guarded({load,offset,wait,split,save_vcc,execz | 4,
            ge,ge20,choose,select20,flip,execz | 1,from5,restore});
        if (!translate(local_mask).contains("(rdna_compare(b4[0], "))
            throw std::runtime_error("missing arm predicate");
        reject(local_mask,21,(20u ^ 24u) << 8); // compare overwrites save
        local_mask.insert(local_mask.begin()+28,{choose,select20});
        reject_at(local_mask,28);
        // A pre-existing unconditional prefix covers both private reads.
        // The wait in the other arm cannot retire a pending word here.
        for (Word displacement : {0u,8u}) {
            auto both = guarded({load,offset+8,wait,split,save_vcc,execz | 4,
                load,offset+displacement,wait,from4,flip,execz | 4,
                load,offset+8-displacement,wait,from4,restore});
            const auto result = decode(both);
            if (result.reads.size() != 1 ||
                !result.source.contains(") ? b4[" + std::to_string(displacement/4) + "] : 0u;") ||
                !result.source.contains(") ? b4[" + std::to_string(2-displacement/4) + "] : 0u;"))
                throw std::runtime_error("missing private scalar definition");
            for (unsigned start : {20u,26u}) {
                reject(both,start,6); // invalid descriptor
                reject(both,start+1,16); // outside mandatory prefix
                reject(both,start+2,0x100); // partial drain
                auto early = both;
                std::swap(early[start+2],early[start+3]);
                reject_at(early,start+2);
                auto pending_arm = both;
                pending_arm[start+2] |= 0x100;
                pending_arm[start+3] = from5;
                reject_at(pending_arm,start+4);
            }
            both.insert(both.begin()+31,from4);
            reject_at(both,31); // conflicting scalar after join
        }
        // The enclosing scalar branch can bypass both arms. Even a
        // four-word read must fit the prefix required before that branch.
        constexpr Word four = 0xf4280106;
        auto outer = guarded({load,offset+8,wait,split,full,scc0 | 13,
            save_vcc,execz | 4,four,offset,wait,from4,flip,execz | 4,
            four,offset,wait,from4,restore});
        const auto nested_pair = decode(outer);
        if (nested_pair.reads.size() != 1 ||
            !nested_pair.source.contains("&& (rdna_compare(0u, id, 1u))) ? b4[3]") ||
            !nested_pair.source.contains("&& (!(rdna_compare(0u, id, 1u)))) ? b4[3]"))
            throw std::runtime_error("outer EXEC bypass lost");
        reject(outer,15,8); // prefix too short
        reject(outer,19,1); // restore outside outer guard
        reject_at(guarded({load,offset+8,wait,split,save_vcc,execz | 5,
            four,offset,load,offset,wait,flip,execz | 1,from5,restore}),22);
        reject_at(guarded({load,offset,split,save_vcc,execz | 1,from5,flip,
                            execz | 1,from5,restore,wait}),18);
        reject_at(guarded({split,save_vcc,execz | 1,0xbe860381,flip,
                            execz | 1,consume,restore}),20);
    }
    // Only the two unconditional requests contribute to the binding.
    // The intervening VCC pair reads inside that prefix on active lanes.
    const auto borrowed = guarded({load,offset,wait,0x7c020a80,0xbe98246a,execz | 5,
                                   0xf4241a86,offset+16,wait,0x7e0a026a,0x7e10026b,restore,
                                   load,offset+24,wait});
    const auto local = decode(borrowed);
    if (local.reads.size() != 2 || local.reads[0].offset || local.reads[1].offset != 24 ||
        local.reads[0].slot != local.reads[1].slot ||
        !local.source.contains("rdna_compare(0u, id, 1u)) ? b4[4] : 0u;") ||
        !local.source.contains("rdna_compare(0u, id, 1u)) ? b4[5] : 0u;"))
        throw std::runtime_error("conditional VCC read changed the mandatory prefix");
    reject(borrowed,21,1u << 25); // register offset
    reject(borrowed,21,1u << 20); // negative displacement
    reject(borrowed,26,2u);       // different descriptor
    auto nested = guarded({full, select_exec, save, execz | 7,
                           0xbe9a247e, execz | 4, load, offset, wait, move,
                           0xbefe041a, restore, consume});
    if (decode(nested).reads.size() != 1) throw std::runtime_error("nested scalar read lost");
    reject(nested, 16, 20u ^ 106u); // undefined outer predicate
    reject(nested, 20, (4u ^ 24u) << 6); // clobber outer save
    // A taken load stays pending across the restore. A skipped wait
    // cannot release a request issued before the branch.
    constexpr Word one = load_lo, use_vcc = 0x7e0a026a;
    auto deferred = guarded({0xbe98247e, execz | 2, one, offset, restore, wait, use_vcc});
    if (!translate(deferred).contains("= b4[0];"))
        throw std::runtime_error("guarded VCC load lost across restore");
    reject(deferred, 19, 0x100);
    reject_at(guarded({one, offset, 0xbe982480, execz | 1, wait, restore, use_vcc}), 20);
    auto uncertain = guarded({0x7d840a80, 0xbe98246a, execz | 6,
                              0xbe9a247e, execz | 3, one, offset, wait,
                              0xbefe041a, restore, use_vcc});
    reject_at(uncertain, 19); // known inner mask cannot prove outer activity
    // Lane-varying VCC cannot prove whether the wave executes the move.
    reject_at(guarded({0xbe860381, 0x7d840a80, 0xbe98246a, execz | 1,
                       0xbe860382, restore, consume}), 18);
    // Reference masks for unsigned VOPC over a wave containing both
    // boundary values. A split sample disproves a constant mask.
    constexpr Word eq = 0x7d840a00, ne = 0x7d8a0a00, lt = 0x7d820a00,
                   le = 0x7d860a00, gt = 0x7d880a00, ge = 0x7d8c0a00;
    constexpr Word id = 261, zero = 128, maximum = 193;
    auto wave = [&](Word op, Word lhs, auto compare) {
        Word active = 0;
        for (unsigned lane = 0; lane < 32; ++lane) {
            const Word value = lane == 31 ? ~0u : lane;
            const Word x = lhs == id ? value : lhs == zero ? 0u : ~0u;
            if (compare(x,value)) active |= 1u << lane;
        }
        auto program = guarded({op | lhs, 0xbe98246a, execz | 3,
                                load, offset, wait, restore});
        if (active && active != ~0u) return reject_at(program,17);
        if (!active) program[17] ^= 6u; // missing descriptor must be skipped
        if (decode(program).reads.size() != unsigned(active != 0))
            throw std::runtime_error("wrong scalar read count for unsigned EXEC mask");
    };
    for (Word lhs : {id,zero,maximum}) {
        wave(eq,lhs,[](Word x, Word y) { return x == y; });
        wave(ne,lhs,[](Word x, Word y) { return x != y; });
        wave(lt,lhs,[](Word x, Word y) { return x < y; });
        wave(le,lhs,[](Word x, Word y) { return x <= y; });
        wave(gt,lhs,[](Word x, Word y) { return x > y; });
        wave(ge,lhs,[](Word x, Word y) { return x >= y; });
    }
    // Distinct inputs may differ. Even identical float inputs may be NaN.
    for (Word cmp : {eq | 264u, 0x7c0c0a00u | id})
        reject_at(guarded({cmp, 0xbe98246a, execz | 3, load, offset, wait, restore}), 17);
    // Replacing VCC removes the earlier proof, even for a nested full save.
    reject_at(guarded({eq | id, eq | zero, 0xbe98246a, execz | 6,
                       0xbe9a247e, execz | 3, load, offset, wait,
                       0xbefe041a, restore}), 20);
    reject_at(guarded({load, offset, ne | id, 0xbe98246a, execz | 1,
                       wait, restore, 0x7e0a0205}), 21); // skipped wait leaves load pending
    // Capture an SCC comparison in a lane mask, then overwrite both
    // SCC and VCC before choosing the index used by position and param0.
    Code fields = fixture(16, 7);
    fields.resize(14);
    fields.insert(fields.end(), {
        0xf4040000u | (12u << 6) | 4u, 0xfa000010u, 0xbf8cc07fu, // s12:13
        0x93800000u | (106u << 16) | (255u << 8) | 13u, (6u << 16) | 9u,
        0x87000000u | (107u << 16) | (131u << 8) | 13u,
        0xbf066a80u, 0x8594807eu, // s20:21 = 0 == vcc_lo ? EXEC : 0
        0x8f000000u | (106u << 16) | (163u << 8) | 107u,
        0xd5010005u, 264u | (261u << 9) | (20u << 18),
        0xf80008cfu, 0x08050805u, 0xf800020fu, 0x05080508u, 0xbf810000u
    });
    auto selected_index = decode(fields);
    if (selected_index.varyings != std::array<unsigned,32>{15} ||
        !selected_index.source.contains("(b0[1] >> 9u) & 63u") ||
        !selected_index.source.contains("r1 << (35u & 31u)") ||
        !selected_index.source.contains("r3 = (0u == r0) ? id : inst") ||
        !selected_index.source.contains("ArchiveVertexOut{float4(as_type<float>(r3), as_type<float>(inst)") ||
        !selected_index.source.contains("), float4(as_type<float>(inst), as_type<float>(r3)"))
        throw std::runtime_error("scalar field or vertex export mismatch");
    fields.resize(14);
    fields.insert(fields.end(), {
        0xb000ff81u, 0x9400ff00u, (5u << 16) | 3u, // signed field of -127
        0x7e0a0a00u, 0xf80008cfu, 0x08050805u, 0xbf810000u
    });
    auto sign = translate(fields);
    if (!sign.contains("(((4294967169u >> 3u) & 31u) ^ 16u) - 16u") ||
        !sign.contains("float(as_type<int>(r0))"))
        throw std::runtime_error("scalar sign extension mismatch");
    // A table in s8:9 supplies a V# loaded into s16:19. Fetch scalars
    // through that descriptor and route a computed difference to param0.
    Code indirect = fixture(20, 5);
    indirect.pop_back();
    indirect.insert(indirect.end(), {
        0xf4080000u | (16u << 6) | 4u, 0xfa000010u, 0xbf8cc07fu,
        0xf4280000u | 8u, 0xfa000020u, 0xbf8cc07fu,
        0x080000f9u | (10u << 17) | (1u << 9), 0x86860603u,
        0xf800000fu | (32u << 4), 10u | (9u << 8) | (6u << 16) | (7u << 24),
        0xbf810000u
    });
    // Move the loads and arithmetic before the position export.
    std::rotate(indirect.begin()+21, indirect.begin()+23, indirect.begin()+31);
    auto stage = decode(indirect);
    if (stage.reads.size() != 2 || !stage.reads[0].raw || stage.reads[0].offset != 16 ||
        stage.reads[1].raw || stage.reads[1].parent != 0 || stage.reads[1].offset != 32 ||
        stage.reads[1].bytes != 16 || stage.varyings[0] != 15 || stage.varyings[1] ||
        !stage.source.contains("attr0 [[user(locn0)]]") ||
        !stage.source.contains("as_type<float>(b1[3]) - as_type<float>(b1[1])"))
        throw std::runtime_error("indirect varying mismatch");
    reject(indirect, 23, 0x100); // pending descriptor
    reject(indirect, 24, 1); // partially defined V#
    reject(indirect, 26, 0x100); // pending constants
    reject(indirect, 28, 1u << 16); // unsupported SDWA selector
    reject(indirect, 32, 0x80); // undefined parameter source
    Code indices = fixture(20, 3);
    indices.insert(indices.begin()+16, {
        0x4a000000u | (6u << 17) | (6u << 9) | 129u,
        0x4c000000u | (7u << 17) | (7u << 9) | 131u,
        0xd56a0006u, 255u | (262u << 9), 0x76543210u,
        0xd5480006u, 262u | (130u << 9) | (131u << 18)
    });
    auto index_src = translate(indices);
    if (!index_src.contains("1u + r0") || !index_src.contains("3u - r1") ||
        !index_src.contains("mulhi(1985229328u, r2)") ||
        !index_src.contains("(r4 >> (2u & 31u)) & ((1u << (3u & 31u)) - 1u)"))
        throw std::runtime_error("index arithmetic mismatch");
    Code selected = code;
    selected.insert(selected.begin()+21, {
        0x7d840000u | (5u << 9) | 131u, // vcc = (id == 3)
        0xbe800300u | (2u << 16) | 255u, 0x40800000u,
        0x020000f9u | (9u << 17) | (2u << 9), 0x868606f3u
    });
    if (!translate(selected).contains("(3u == id) ? 1082130432u : 3212836864u"))
        throw std::runtime_error("conditional routing mismatch");
    reject(selected, 22, (2u ^ 106u) << 16); // overwritten predicate
    reject(selected, 25, 1u << 16); // unsupported SDWA
    reject(code, 1, 1); // count mask
    reject(code, 5, 1); // wrong m0 source
    reject(code, 6, 1); // wrong message
    reject(code, 10, 1); // altered connectivity
    reject(code, 11, 0x10); // outstanding exports
    reject(code, 12, 1u << 8); // wrong vertex count
    reject(code, 14, 1u << 9); // undefined input
    auto clamped = code;
    clamped[19] |= 1u << 15;
    if (!translate(clamped).contains("saturate(p")) throw std::runtime_error("missing MAD clamp");
    reject(code, 19, 1u << 11); // MAD OP_SEL remains unsupported
    reject(code, 21, 1); // incomplete position
    reject(code, 22, 2); // undefined component
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
