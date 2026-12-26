#pragma once
#include "scoped_effect_vertex.hpp"

namespace {
void test_scoped_effect_vertex() {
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
    auto input=[&](uint64_t at,size_t count) {
        check(at==pointer+16 && count==sizeof(values));
        ++fetches;
        auto bytes=std::bit_cast<std::array<uint8_t,16>>(values);
        return std::vector<uint8_t>(bytes.begin(),bytes.end());
    };
    auto execute=[&](unsigned lane) {
        auto bytes=std::bit_cast<std::array<uint8_t,sizeof(program)>>(program);
        return scoped_detail::run_effect_vertex(bytes,user,lane,input);
    };
    for (unsigned lane=0;lane<3;++lane) {
        values[0]=.25f*lane;
        const auto vertex=execute(lane);
        check(vertex.position==values && vertex.uv==std::array<float,2>{1,0} &&
              vertex.color==std::array<float,4>{1,.75f,.5f,values[0]});
    }
    check(fetches==3);
    auto reject=[&](unsigned lane) {
        try { execute(lane); }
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
}
}
