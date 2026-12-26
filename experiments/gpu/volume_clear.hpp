#pragma once

#include "gpu/buffer_view.hpp"
#include "gpu/submission.hpp"
#include <array>
#include <cstring>

namespace ps5::gpu {
// The caller verifies the registered compute entry and the group origin.
// Every instruction through S_ENDPGM is mandatory. Bytes following the
// terminator may belong to allocation metadata.
inline bool volume_clear_kernel(std::span<const Word> code) {
    size_t pc = 0;
    auto word = [&](Word value) { return pc < code.size() && code[pc++] == value; };
    if (!word(0xbfa00001)) return false; // S_INST_PREFETCH
    // V_LSHL_ADD_U32 v[4:6] = (group s[10:12] << 2) + local v[0:2].
    for (Word axis = 0; axis < 3; ++axis)
        if (!word(0xd7460000u | (4 + axis)) ||
            !word((10 + axis) | (130u << 9) | ((256 + axis) << 18))) return false;
    for (Word lane = 0; lane < 4; ++lane) // V_MOV_B32 v[0:3], inline zero
        if (!word(0x7e000200u | (lane << 17) | 128u)) return false;
    // S_LOAD_DWORDX8 s[12:19], s[20:27], s[28:35] from s[8:9].
    for (Word i = 0; i < 3; ++i)
        if (!word(0xf40c0000u | ((12 + i*8) << 6) | (8u/2)) ||
            !word((125u << 25) | (i*32))) return false;
    auto store = [&](Word sgpr) { // IMAGE_STORE 3D, XYZW, v[4:6], v[0:3]
        return word(0xf0200000u | (15u << 8) | (2u << 3)) &&
               word(((sgpr / 4) << 16) | 4u);
    };
    return store(0) && word(0xbf8cc07f) && // S_WAITCNT lgkmcnt(0)
           store(12) && store(20) && store(28) && word(0xbf810000);
}

struct VolumeClearTarget {
    BufferRange color, keys;
};

namespace volume_clear_detail {
// AnyPS5 7251c7a8 Graphics/src/TextureTiling.cpp DescribeSurface:
// 3D R64KBX is thin. 8-byte pixels occupy a 128x64 tile per slice.
// DccMetadata.cpp DccKeyCount uses one key per 256 guest bytes for 3D.
inline constexpr size_t tile = 65536, bytes = 64 * tile;

inline void disjoint(BufferRange a, BufferRange b) {
    if (a.address < b.address + b.bytes && b.address < a.address + a.bytes)
        throw Error{"volume_clear_alias",0,a.address,a.bytes,"resource"};
}

inline void check(VolumeClearTarget t) {
    if (!t.color.address || t.color.address % tile || t.color.bytes != bytes ||
        !t.keys.address || t.keys.address % 4096 || t.keys.bytes != bytes/256)
        throw Error{"invalid_volume_clear_range",0};
    check_resource_range(t.color.address,t.color.bytes);
    check_resource_range(t.keys.address,t.keys.bytes);
    disjoint(t.color,t.keys);
}

inline VolumeClearTarget target(std::span<const Word,8> d) {
    // 64 cubed, RGBA16F, identity selectors, one mip, pipe-aligned DCC.
    constexpr Word side = 64 - 1;
    if ((d[1] & ~255u) != ((71u << 20) | ((side & 3u) << 30)) ||
        d[2] != ((side >> 2) | (side << 14)) || d[3] != 0xa1b00fac ||
        d[4] != side || d[5] != 0x700000 || (d[6] & 0xffffff) != 0x6b0000)
        throw Error{"unsupported_volume_clear_target",0};
    VolumeClearTarget t{
        {(Address(d[0]) << 8) | (Address(d[1] & 255) << 40), bytes},
        {(Address(d[7]) << 16) | (Address(d[6] >> 24) << 8), bytes/256}};
    check(t);
    return t;
}

inline BufferRange table(std::span<const Word> user) {
    if (user.size() < 10) throw Error{"missing_compute_user_data",0};
    const BufferRange r{user[8] | (Address(user[9]) << 32), 3 * 8 * sizeof(Word)};
    if (!r.address || r.address % 4) throw Error{"invalid_volume_clear_table",0};
    check_resource_range(r.address,r.bytes);
    return r;
}
}

inline BufferRange volume_clear_table(std::span<const Word> code, std::span<const Word> user,
        Word resource1, Word resource2, std::array<Word,3> threads, std::span<const Word> dispatch) {
    if (!volume_clear_kernel(code)) throw Error{"unsupported_volume_clear_kernel",0};
    if (resource1 != 0x402c0101 || resource2 != 0x1394 || threads != std::array<Word,3>{4,4,4} ||
        !std::ranges::equal(dispatch,std::array<Word,5>{0xc0031500,16,16,16,0x41}))
        throw Error{"unsupported_volume_clear_grid",0};
    const auto table = volume_clear_detail::table(user);
    const auto direct = volume_clear_detail::target(user.first<8>());
    volume_clear_detail::disjoint(table,direct.color);
    volume_clear_detail::disjoint(table,direct.keys);
    return table;
}

// Use only the exact table read at volume_clear_table's validated address.
// Ownership, command/program exclusion and atomic publication belong to
// the paused submitter.
inline std::array<VolumeClearTarget,4> volume_clear_targets(std::span<const Word> user,
                                                          std::span<const uint8_t> table) {
    const auto range = volume_clear_detail::table(user);
    if (table.size() != range.bytes) throw Error{"invalid_volume_clear_table",0};
    std::array<Word,24> words;
    std::memcpy(words.data(),table.data(),table.size());
    std::array<VolumeClearTarget,4> out;
    out[0] = volume_clear_detail::target(user.first<8>());
    for (size_t i = 1; i < out.size(); ++i)
        out[i] = volume_clear_detail::target(std::span(words).subspan(8*(i-1)).first<8>());
    for (size_t i = 0; i < out.size(); ++i)
        for (auto part : {out[i].color,out[i].keys}) {
            volume_clear_detail::disjoint(range,part);
            for (size_t j = 0; j < i; ++j) {
                volume_clear_detail::disjoint(out[j].color,part);
                volume_clear_detail::disjoint(out[j].keys,part);
            }
        }
    return out;
}

inline void volume_clear_rows(VolumeClearTarget t, auto&& visit) {
    volume_clear_detail::check(t);
    // TextureSwizzleEquations.hpp {27,8}: bit 15 is x[6] and the slice
    // XOR affects only bits 8..11. Every active texel is overwritten in
    // the low half of each tile. Keep the physical padding byte-exact.
    constexpr auto tile = volume_clear_detail::tile;
    for (size_t off = 0; off < t.color.bytes; off += tile)
        visit(BufferRange{t.color.address+off,tile/2});
}

inline std::array<Resource,2> volume_clear_materialize(VolumeClearTarget t, Snapshot prior_color) {
    volume_clear_detail::check(t);
    if (prior_color.address != t.color.address || prior_color.data.size() != t.color.bytes)
        throw Error{"invalid_volume_clear_snapshot",0,prior_color.address,prior_color.data.size(),"resource"};
    Resource color{t.color.address,{prior_color.data.begin(),prior_color.data.end()}};
    volume_clear_rows(t,[&](BufferRange row) {
        std::fill_n(color.bytes.data()+(row.address-t.color.address),row.bytes,0);
    });
    // The stores cover every logical pixel, regardless of the old keys.
    // MarkDccUncompressed applies to the complete stored 3D surface.
    return {std::move(color),Resource{t.keys.address,std::vector<uint8_t>(t.keys.bytes,0xff)}};
}
}
