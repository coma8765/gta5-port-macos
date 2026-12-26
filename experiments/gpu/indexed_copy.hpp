#pragma once

#include "gpu/guest_surface_write.hpp"
#include "gpu/indexed_copy_views.hpp"
#include "gpu/shader/indexed_program.hpp"
#include "../live/scoped_linear_copy.hpp"
#include "../live/scoped_shader_key.hpp"

namespace ps5::gpu {
namespace indexed_copy_detail {
struct Views {
    BufferRange output;
    std::span<const uint8_t> input;
    std::optional<TiledSurface> tiles;
};

inline bool overlaps(BufferRange a, BufferRange b) {
    return a.bytes && b.bytes && (a.address < b.address ?
        b.address - a.address < a.bytes : a.address - b.address < b.bytes);
}

inline void protect(BufferRange r, std::span<const BufferRange> reserved) {
    for (auto other : reserved)
        if (overlaps(r,other)) throw Error{"indexed_copy_alias",0,r.address,r.bytes};
}

struct Parameters {
    BufferRange constants, table;
    std::array<Word,12> args;
    std::array<Word,8> dst;
};

inline Parameters parameters(std::span<const Word,14> user, std::span<const Snapshot> original,
                             std::span<const Snapshot> current, std::span<const BufferRange> reserved) {
    const Float4Buffer cb(user.subspan<8,4>(),3);
    const BufferRange constants{cb.address(),cb.size_bytes()};
    const BufferRange table{user[12] | (Address(user[13]) << 32),32};
    check_resource_range(table.address,table.bytes);
    if (!table.address || table.address % 4)
        throw Error{"invalid_indexed_copy_pointer",0,table.address,table.bytes};
    // The shader loads 48 bytes but does not consume the final dword.
    // A packed T# can begin there. Both loads must see identical storage.
    if (overlaps(constants,table) && table.address != constants.address+44)
        throw Error{"indexed_copy_alias",0,table.address,table.bytes};
    auto immutable = [&](BufferRange r, auto& words) {
        protect(r,reserved);
        const auto bytes = resource_range(r.address,r.bytes,current);
        if (!std::ranges::equal(bytes,resource_range(r.address,r.bytes,original)))
            throw Error{"changed_indexed_copy_input",0,r.address,r.bytes};
        std::memcpy(words.data(),bytes.data(),bytes.size());
    };
    std::array<Word,12> args;
    std::array<Word,8> dst;
    immutable(constants,args);
    immutable(table,dst);
    return {constants,table,args,dst};
}

// Both paths copy raw unsigned components. The RG16_UINT operation changes
// layout only; a later sample may view the same bits as RG16_FLOAT.
inline Views views(std::span<const Word,14> user, std::array<Word,3> groups,
                   std::span<const Snapshot> original, std::span<const Snapshot> current,
                   std::span<const BufferRange> reserved) {
    const auto [constants,table,args,dst] = parameters(user,original,current,reserved);
    const auto output = indexed_copy_destination(dst);
    if (!output || output->keys.bytes || output->color.bytes > max_submission_bytes)
        throw Error{"unsupported_indexed_copy_output",0};
    const auto source = user.first<8>();
    const BufferRange input{(Address(source[0]) << 8) | (Address(source[1] & 255) << 40),
                            output->color.bytes};
    const auto target = output->color;
    check_resource_range(input.address,input.bytes);
    if (overlaps(input,target)) throw Error{"indexed_copy_alias",0,target.address,target.bytes};
    for (auto plane : {input,target}) {
        protect(plane,reserved);
        if (overlaps(plane,table) || overlaps(plane,constants))
            throw Error{"indexed_copy_alias",0,plane.address,plane.bytes};
    }
    std::optional<TiledSurface> tiles;
    if (dst[3] == 0x91b0022c) {
        try {
            runtime::live_profile::validate_linear_copy(user,args,dst,groups,input.address,target.address);
        } catch (const std::runtime_error&) {
            throw Error{"invalid_indexed_copy_extent",0};
        }
        // Complete 128x128 four-byte tile. No padding needs preservation.
        tiles = rgba_tiles(target.address,128,128);
        if (tiles->size != target.bytes) throw Error{"invalid_indexed_copy_extent",0};
    } else {
        // Both T# views must describe exactly the same dense R8_UINT plane
        // geometry. No mip, partial group, offset, metadata or layer copies.
        const auto src = indexed_copy_destination(source);
        const Word width = 1 + (dst[1] >> 30) + ((dst[2] & 4095) << 2);
        const Word height = 1 + (dst[2] >> 14);
        if (dst[3] != 0x90000204 || !src || src->keys.bytes || src->color.bytes != input.bytes ||
            (source[1] >> 8) != (dst[1] >> 8) || !std::equal(source.begin()+2,source.end(),dst.begin()+2) ||
            args[0] || args[1] || args[4] || args[5] || args[8] != width || args[9] != height ||
            args[10] != 1 || height % 8 || groups != std::array<Word,3>{width/8,height/8,1})
            throw Error{"invalid_indexed_copy_extent",0};
    }
    resource_range(target.address,target.bytes,current);
    return {target,resource_range(input.address,input.bytes,current),tiles};
}

inline auto resolve_program(const SubmissionCapture& capture, const GridStep& grid,
                            std::span<const Snapshot> current, bool array, auto decode) try {
    namespace live = ps5::runtime::live_profile;
    const auto& words = capture.commands.words;
    const auto at = grid.offset;
    if (at > words.size() || words.size()-at < 5 || words[at] != 0xc0031500 ||
        words[at+1] != grid.x || words[at+2] != grid.y || words[at+3] != grid.z ||
        words[at+4] != grid.control || grid.control != 0x41)
        throw Error{"invalid_indexed_copy_grid",at};
    auto sh = [&](Word reg) {
        auto value = register_value(grid.registers,0x2c00+reg);
        if (!value) throw Error{"missing_indexed_copy_register",at,0x2c00+reg};
        return *value;
    };
    for (Word reg = 0x2e04; reg <= 0x2e06; ++reg)
        if (register_value(grid.registers,reg).value_or(0))
            throw Error{"invalid_indexed_copy_origin",at};
    if (sh(0x207) != 8 || sh(0x208) != 8 || sh(0x209) != 1 || sh(0x20d) > 255 ||
        sh(0x212) != 0x402c0101 || sh(0x213) != 0xb9c)
        throw Error{"unsupported_indexed_copy_layout",at};
    const auto program = bind_indexed_program(capture.resources,grid);
    auto verify = [&](Address address, std::span<const uint8_t> bytes) {
        if (!std::ranges::equal(bytes,resource_range(address,bytes.size(),current)))
            throw Error{"changed_indexed_copy_program",at,address,bytes.size()};
    };
    verify(program.header_address,program.header);
    verify(program.code_address,program.code);
    if (program.entry != program.code_address || program.code.size() != (array ? 384u : 336u) ||
        live::scoped_shader_key(program.code) != (array ? live::scoped_copy_array_key : live::scoped_copy_2d_key))
        throw Error{"unsupported_indexed_copy_kernel",at};
    std::array<Word,14> user;
    for (Word i = 0; i < user.size(); ++i) user[i] = sh(0x240+i);
    std::vector<Snapshot> original;
    original.reserve(capture.resources.size());
    for (const auto& r : capture.resources) original.push_back({r.address,r.bytes});
    const std::array<BufferRange,5> reserved{{
        {capture.commands.address,words.size()*4},
        {capture.vertex.address,capture.vertex.words.size()*4},
        {capture.fragment.address,capture.fragment.words.size()*4},
        {program.header_address,program.header.size()},
        {program.code_address,program.code.size()}}};
    return decode(user,{grid.x,grid.y,grid.z},original,current,reserved);
} catch (Error& e) {
    e.offset = grid.offset;
    throw;
}

inline Views resolve(const SubmissionCapture& capture, const GridStep& grid, std::span<const Snapshot> current) {
    return resolve_program(capture,grid,current,false,views);
}

inline Resource materialize(const Views& v) {
    if (!v.tiles) return {v.output.address,{v.input.begin(),v.input.end()}};
    Resource out{v.output.address,std::vector<uint8_t>(v.output.bytes)};
    write_guest_surface(*v.tiles,v.input,out.bytes);
    return out;
}
} // namespace indexed_copy_detail

inline BufferRange indexed_copy_2d_extent(const SubmissionCapture& capture, const GridStep& grid,
                                          std::span<const Snapshot> current) {
    return indexed_copy_detail::resolve(capture,grid,current).output;
}

inline Resource indexed_copy_2d(const SubmissionCapture& capture, const GridStep& grid,
                                std::span<const Snapshot> current) {
    return indexed_copy_detail::materialize(indexed_copy_detail::resolve(capture,grid,current));
}
} // namespace ps5::gpu
