#include "services/geometry_fusion.hpp"

#include <string_view>

using namespace ps5::services;
namespace {
using Image = std::vector<uint8_t>;
constexpr uint32_t jump = 0xbe802006, swap = 0xbefd2106, pad = 0xbf9f0000, nop = 0xbf800000;
constexpr uint32_t get = 0xbe8a1f00, add = 0x800a0aff, carry = 0x820b0b80;

void check(bool ok) {
    if (!ok) throw std::runtime_error("geometry fusion regression");
}
void rejects(std::string_view reason, auto run) {
    try { run(); }
    catch (const std::runtime_error& error) { check(reason == error.what()); return; }
    throw std::runtime_error("invalid shader halves accepted");
}
void emit(Image& dst, uint32_t word) {
    for (int i = 0; i < 4; ++i) dst.push_back(uint8_t(word >> (8*i)));
}
Image words(std::initializer_list<uint32_t> list) {
    Image out;
    for (auto word : list) emit(out,word);
    return out;
}
Image half(Image code, const Image& constants = {}) {
    const auto bytes = uint32_t(code.size());
    code.insert(code.end(),constants.begin(),constants.end());
    code.insert(code.end(),{'b','a','r','e','f','o','o','t'});
    code.resize(code.size()+12);
    emit(code,bytes);
    return code;
}

void splice() {
    const auto back = words({0x7e000281,0xbf810000,pad});
    for (auto transfer : {jump,swap}) {
        for (size_t n : {0,1,63,64,65}) {
            Image prefix;
            for (size_t i=0; i<n; ++i) emit(prefix,0x7e000280);
            Image original = prefix;
            emit(original,transfer);
            emit(original,pad);
            emit(original,pad);
            const auto front = half(original);
            const auto offset = n == 0 ? 0u : n <= 64 ? 256u : 512u;
            check(geometry_fusion_back_offset(front) == offset);
            while (prefix.size() < offset) emit(prefix,nop);
            prefix.insert(prefix.end(),back.begin(),back.end());
            check(fuse_geometry_code(front,back,0) == prefix);
        }
    }
}

void constants() {
    const auto data = words({9,8,7,6,5,4,3,2});
    const auto back = words({nop,0xbf810000});
    // Both PC references must be evaluated at the PC following GETPC.
    // A literal shaped like GETPC must never be interpreted as code.
    auto code = words({0xbe8003ff,get, get,add,36,carry, get,add,20+31,carry, swap,pad});
    const auto front = half(code,data);
    auto expected = words({0xbe8003ff,get, get,add,260,carry, get,add,244+31,carry});
    while (expected.size() < 256) emit(expected,nop);
    expected.insert(expected.end(),back.begin(),back.end());
    expected.resize(272);
    expected.insert(expected.end(),data.begin(),data.end());
    check(fuse_geometry_code(front,back,2) == expected);
    check(front == half(code,data));

    // One program-local reference and a backward move of the data itself.
    auto padded = words({get,add,4,carry,get,add,492,carry,jump});
    while (padded.size() < 512) emit(padded,pad);
    const auto moved = fuse_geometry_code(half(padded,data),back,2);
    const auto prefix = words({get,add,4,carry,get,add,252,carry});
    check(moved.size() == 304 && std::equal(prefix.begin(),prefix.end(),moved.begin()));
    check(std::equal(data.begin(),data.end(),moved.begin()+272));

    // Hide relocation-like data in VOP3 literals, MIMG NSA and SMEM.
    const auto opaque = words({0xd5410000,255,get,0xf0000002,0,get,0xf4000000,get,jump});
    const auto fused = fuse_geometry_code(half(opaque,data),back,2);
    check(std::equal(opaque.begin(),opaque.end()-4,fused.begin()));
}

void malformed() {
    const auto back = words({0xbf810000});
    const auto data = words({1,2,3,4});
    const auto front = half(words({nop,jump}));
    rejects("invalid_geometry_half_size",[&]{ fuse_geometry_code(front,{},0); });
    rejects("invalid_geometry_half_size",[&]{ fuse_geometry_code(Image(25),back,0); });
    rejects("missing_geometry_trailer",[&]{ fuse_geometry_code(Image(64),back,0); });
    for (auto bytes : {0,3,12}) {
        auto bad = front;
        bad[bad.size()-4] = uint8_t(bytes);
        rejects("invalid_geometry_program_size",[&]{ fuse_geometry_code(bad,back,0); });
    }
    for (auto terminator : {nop,pad,0xbe802004u,0xbefd2104u})
        rejects("missing_geometry_transfer",[&]{ fuse_geometry_code(half(words({terminator,pad})),back,0); });
    rejects("geometry_fusion_size_limit",[&]{ fuse_geometry_code(front,Image(4u<<20),0); });
    rejects("invalid_geometry_constant_size",[&]{ fuse_geometry_code(front,back,UINT32_MAX); });
    auto reject_prefix = [&](std::string_view reason, Image prefix) {
        emit(prefix,jump);
        rejects(reason,[&]{ fuse_geometry_code(half(prefix,data),back,1); });
    };
    reject_prefix("unsupported_geometry_instruction",words({0xffffffff}));
    reject_prefix("truncated_geometry_instruction",words({0xbe8003ff}));
    reject_prefix("truncated_geometry_instruction",words({0xd5410000,255}));
    reject_prefix("unsupported_geometry_pc_reference",words({get,add,16}));
    reject_prefix("unsupported_geometry_pc_reference",words({get,add^256,16,carry}));
    reject_prefix("unsupported_geometry_pc_reference",words({get,add,16,carry^1}));
    for (uint32_t literal : {12u,15u,32u,UINT32_MAX})
        reject_prefix("invalid_geometry_constant_reference",words({get,add,literal,carry}));
}

void resources() {
    using Pair = std::array<uint32_t,2>;
    check(fuse_geometry_resources(0,0,0,0) == Pair{});
    // Preserve unrelated back fields, select each maximum independently,
    // and take both USER_SGPR components plus OFFCHIP_LDS_EN from front.
    check(fuse_geometry_resources(0x60000005,0x0805000a,0x81100007,0x02030031)
          == Pair{0xe1100007,0x0a07000b});
    check(fuse_geometry_resources(0x20000007,0x00020000,0x40000003,0x0805003f)
          == Pair{0x40000007,0x00020001});
    // Same total VGPR use, then a 64-register gap in either direction.
    check(fuse_geometry_resources(2,0xc0000000,2,0xc0000000) == Pair{2,0});
    check(fuse_geometry_resources(2,0x80000000,2,0) == Pair{2,0x10000000});
    check(fuse_geometry_resources(2,0,2,0x80000000) == Pair{2,0x10000000});
    check(fuse_geometry_resources(63,0,0,0xf0000000) == Pair{63,0});
}
}

int main() {
    splice();
    constants();
    malformed();
    resources();
}
