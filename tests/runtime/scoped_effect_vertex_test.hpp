#pragma once
#include "scoped_effect_vertex.hpp"

namespace {
void test_effect_vertex_gather() {
    using W=uint32_t;
    auto bits=[](float x) { return std::bit_cast<W>(x); };
    std::array<W,22> program{
        0xbefc03ff,0x1003,0xbf900009,0xbefe0481,0xf8000941,0,0xbefe0487,
        0x7e20020b,                      // v_mov_b32 v16, s11
        0x4222200a,bits(.25f),           // v_madak_f32 v17, s10, v16, 0.25
        0x7e241111,0x34262484,           // v18=trunc(v17), v19=v18<<4
        0xdc388000,0x01080013,0xbf8c3f70, // global_load_dwordx4 v[1:4], v19, s[8:9]
        0xf80008cf,0x04030201,0xf800020f,0x01020304,0xf8000213,0x0302,0xbf810000};
    constexpr uint64_t base=0x1234567800;
    std::array<W,4> user{W(base),W(base>>32),bits(1.f),bits(1.5f)};
    const std::array<float,4> values{.25f,.5f,.75f,1.f};
    uint64_t expected=base+16;
    unsigned fetches=0;
    bool truncated=false;
    auto input=[&](uint64_t at,size_t n) {
        ++fetches;
        check(at==expected && n==16);
        auto bytes=std::bit_cast<std::array<uint8_t,16>>(values);
        return std::vector<uint8_t>(bytes.begin(),bytes.end()-truncated);
    };
    auto run=[&] {
        const auto code=std::bit_cast<std::array<uint8_t,sizeof(program)>>(program);
        return scoped_detail::run_effect_vertex(code,user,1,input);
    };
    check(run().position==values); // 1.75 -> 1
    expected=base;
    user[3]=bits(-1.f);
    check(run().position==values); // -0.75 -> 0
    // 4097 squared rounds to 16785408 before addition. Fusing gives 3.
    user[2]=user[3]=bits(4097.f);
    program[9]=bits(-16785406.f);
    expected=base+32;
    check(run().position==values && fetches==3);

    auto reject=[&](W& field,W value) {
        const auto saved=field;
        field=value;
        try { run(); }
        catch (const std::runtime_error& e) {
            field=saved;
            check(std::string_view(e.what())=="unsupported_scoped_effect_vertex");
            return;
        }
        throw std::runtime_error("invalid_vertex_gather_accepted");
    };
    user[2]=user[3]=bits(1.f);
    program[9]=bits(.25f);
    expected=base+16;
    reject(user[3],bits(0x1p31f));
    reject(user[3],bits(-0x1.000002p31f));
    reject(user[3],bits(std::numeric_limits<float>::infinity()));
    reject(user[3],bits(std::numeric_limits<float>::quiet_NaN()));
    reject(program[8],0x42222110); // MADAK with vector first operand
    reject(program[10],0x7e24100b); // scalar conversion source
    reject(program[11],0x34262511); // dynamic shift
    reject(program[12],0xdc38800c); // byte displacement
    reject(program[12],0xdc398000); // GLC
    reject(program[13],0x017d0012); // VGPR-only address
    reject(program[13],0x01090013); // odd SGPR pair
    user[0]=0xffffffe8;
    reject(user[1],0xffff); // last eight bytes extend past 48 bits
    user[0]=W(base);
    check(fetches==3);
    truncated=true;
    reject(user[3],bits(1.5f));
    check(fetches==4);
}

void test_scoped_effect_vertex() {
    test_effect_vertex_gather();
    // Synthetic GFX10 program. Fetch four floats from a user-supplied
    // scalar pointer, then export position, reversed color and constant UV.
    std::array<uint32_t,23> program{
        0xbefc03ff,0x1003,0xbf900009,     // allocate 1 primitive, 3 vertices
        0xbefe0481,0xf8000941,0,          // exec=1, export primitive
        0xbefe0487,                       // exec=7
        0xf4080304,0xfa000010,0xbf8cc07f, // s_load_dwordx4 s[12:15], s[8:9], 16
        0x7e02020c,0x7e04020d,0x7e06020e,0x7e08020f,
        0x7e0c02f2,0x7e0e0280,
        0xf80008cf,0x06030201,0xf800020f,0x01020304,0xf8000213,0x00000706,
        0xbf810000};
    constexpr uint64_t pointer=0x1234567800;
    std::array<uint32_t,4> user{uint32_t(pointer),uint32_t(pointer>>32)};
    std::array<float,4> values{.25f,.5f,.75f,1.f};
    unsigned fetches=0;
    uint64_t expected=pointer+16;
    auto input=[&](uint64_t at,size_t count) {
        check(at==expected && count==sizeof(values));
        ++fetches;
        auto bytes=std::bit_cast<std::array<uint8_t,16>>(values);
        return std::vector<uint8_t>(bytes.begin(),bytes.end());
    };
    auto execute=[&](unsigned lane,uint32_t first=0) {
        auto bytes=std::bit_cast<std::array<uint8_t,sizeof(program)>>(program);
        return scoped_detail::run_effect_vertex(bytes,user,lane,input,first);
    };
    for (unsigned lane=0;lane<3;++lane) {
        values[0]=.25f*lane;
        const auto vertex=execute(lane);
        check(vertex.position==values && vertex.uv==std::array<float,2>{1,0} &&
              vertex.color==std::array<float,4>{1,.75f,.5f,values[0]});
    }
    check(fetches==3);
    auto reject=[&](unsigned lane,uint32_t first=0) {
        try { execute(lane,first); }
        catch (const std::runtime_error& e) {
            check(std::string_view(e.what())=="unsupported_scoped_effect_vertex");
            return;
        }
        throw std::runtime_error("invalid_effect_vertex_accepted");
    };
    reject(3);
    program[7]=0xffffffff;
    reject(0);
    check(fetches==3);
    program[7]=0xf4080304;
    values[0]=std::numeric_limits<float>::infinity();
    reject(0);
    values[0]=0.f;
    program.back()=0xbf800000;
    reject(0);
    // Indexed float4 from v5 with a four-channel descriptor. The second
    // vertex addresses the final record, the third must never fetch it.
    program.back()=0xbf810000;
    program[7]=0xe00c2000; // buffer_load_format_xyzw v[1:4], v5, s[8:11], 0 idxen
    program[8]=0x80020105;
    for (unsigned i=10;i<14;++i) program[i]=0xbf8c3f70; // s_waitcnt vmcnt(0)
    user[1]|=16u<<16;
    user[2]=2;
    user[3]=(77u<<12)|0xfac;
    check(execute(1).position==values);
    const auto count=fetches;
    reject(2);
    check(fetches==count);

    // v5 addresses absolute record first+lane. Reject both an out-of-range
    // descriptor index and a wrapped index before calling the input provider.
    check(execute(0,1).position==values);
    reject(1,1);
    reject(2,UINT32_MAX); // would wrap to the valid record 1
    check(fetches==count+1);

    // V_CNDMASK selects by primitive-local lane even beyond a wave boundary.
    program[10]=0xbe8c0482; // s_mov_b64 s[12:13], 2
    program[11]=0xd5010001; // v_cndmask_b32 v1, 0, 1.0, s[12:13]
    program[12]=(12u<<18)|(242u<<9)|128u;
    constexpr uint32_t first=65;
    user[2]=first+3;
    for (unsigned lane=0;lane<3;++lane) {
        expected=pointer+16*(first+lane);
        auto position=values;
        position[0]=lane==1 ? 1.f : 0.f;
        check(execute(lane,first).position==position);
    }
    check(fetches==count+4);
}
}
