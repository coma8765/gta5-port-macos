#pragma once

#include "../live/scoped_shader_key.hpp"
#include "gpu/scalar_views.hpp"
#include "gpu/shader/indexed_program.hpp"

#include <bit>
#include <cstring>

namespace ps5::gpu {
namespace indexed_scatter_detail {
// Complete registered compute allocation, including data past S_ENDPGM.
// One group of 64 lanes along X. For t = first + global_id.x, q = t / width,
// active lanes (q < count) copy src[t] to dst[map[q]*width + t%width].
inline constexpr std::string_view key =
    "2b55eb300df818c5649603e0a9f906ce1662aae94b21b2d496b512cb412c711b";
inline constexpr Word record_limit = max_submission_bytes / 16;

// AnyPS5 FPRecipIFlag32 uses 1.0f / float(width). Compute the 24-bit
// significand with integer round-to-nearest-even, scale by 2^32 and truncate
// to uint. Width 1 would overflow V_CVT_U32_F32. All supported widths are
// exactly representable as binary32, and scaling by a power of two is exact.
inline Word reciprocal(Word width) {
    if (width < 2 || width > record_limit) throw Error{"invalid_scatter_width",0};
    const unsigned shift = 23 + std::bit_width(width-1);
    const Address numerator = Address{1} << shift;
    auto mantissa = numerator / width;
    const auto twice = 2 * (numerator % width);
    if (twice > width || (twice == width && (mantissa & 1))) ++mantissa;
    const Word seed = Word(shift > 32 ? mantissa >> (shift-32) : mantissa << (32-shift));
    // V_MAD_U64_U32, V_MUL_HI_U32 and two conditional selects perform
    // one reciprocal correction. The high word selects subtraction.
    const Address product = Address(seed) * width;
    const Word delta = product >> 32 ? Word(product) : -Word(product);
    const Word adjust = Word((Address(delta) * seed) >> 32);
    return product >> 32 ? seed - adjust : seed + adjust;
}

inline Word quotient(Word t, Word width, Word inverse) {
    const Word q = Word((Address(t) * inverse) >> 32);
    const Word product = q * width;
    // V_CMP_GE, V_CMP_LE, S_AND and both V_ADDC operations. The second
    // add is -1 + the no-borrow flag. Verify every lane, including padding.
    const Word corrected = q + Word(t >= product && t-product >= width) - Word(t < product);
    if (Address(q)*width > UINT32_MAX || Address(corrected)*width > t ||
        t-Address(corrected)*width >= width)
        throw Error{"invalid_scatter_division",0};
    return corrected;
}

struct Plan {
    BufferRange output{};
    std::span<const uint8_t> source, prior;
    struct Run { size_t from, to, bytes; };
    std::vector<Run> runs;

    Resource stage() const {
        // The ordered queue publishes one whole snapshot. Preserve gaps,
        // prefixes and the tail from this version, never the initial one.
        Resource result{output.address,{prior.begin(),prior.end()}};
        for (const auto& run : runs)
            std::memcpy(result.bytes.data()+run.to,source.data()+run.from,run.bytes);
        return result;
    }
};

// Separate the resource proof from the registered-kernel identity check so
// generated tests can exercise scatter semantics without a guest program.
inline Plan plan(const SubmissionCapture& capture, const GridStep& grid,
                 std::span<const Snapshot> memory, const IndexedProgram& program) {
    const auto at = grid.offset;
    const auto& words = capture.commands.words;
    if (at > words.size() || words.size()-at < 5 || words[at] != 0xc0031500 ||
        !grid.x || grid.x > record_limit/64 || grid.y != 1 || grid.z != 1 || grid.control != 0x41 ||
        words[at+1] != grid.x || words[at+2] != grid.y || words[at+3] != grid.z || words[at+4] != grid.control)
        throw Error{"invalid_scatter_grid",at};
    auto sh = [&](Word reg) {
        auto value = register_value(grid.registers,0x2c00+reg);
        if (!value) throw Error{"missing_scatter_register",at,0x2c00+reg,4};
        return *value;
    };
    for (Word reg = 0x2e04; reg <= 0x2e06; ++reg)
        if (register_value(grid.registers,reg).value_or(0)) throw Error{"invalid_scatter_origin",at};
    if (sh(0x207) != 64 || sh(0x208) != 1 || sh(0x209) != 1 ||
        sh(0x212) != 0x402c0081 || sh(0x213) != 0xa0)
        throw Error{"unsupported_scatter_layout",at};

    std::array<Word,16> user;
    for (Word i = 0; i < user.size(); ++i) user[i] = sh(0x240+i);
    auto view = [&](Word i, Word stride) -> BufferView {
        const Address base = user[i] | (Address(user[i+1]&65535) << 32);
        const Word count = user[i+2];
        if (!base || base%4 || user[i+1]>>16 != stride || !count ||
            count > max_submission_bytes/stride || user[i+3] != 0x5204)
            throw Error{"invalid_scatter_buffer",at,base};
        const auto size = size_t(stride)*count;
        const auto bytes = resource_range(base,size,memory);
        if (!std::ranges::any_of(memory,[&](auto r){ return r.address == base && r.data.size() == size; }))
            throw Error{"invalid_scatter_extent",at,base,size};
        return {base,stride,count,bytes};
    };
    const auto map = view(0,4), source = view(4,16), output = view(8,16);
    const Float4Buffer constants(std::span<const Word>(user).last<4>(),1);
    auto disjoint = [&](Address base, size_t size) {
        const auto dst = output.address;
        if (size && (base < dst ? dst-base < size : base-dst < output.bytes.size()))
            throw Error{"indexed_scatter_alias",at,base,size};
    };
    for (const auto* b : {&capture.commands,&capture.vertex,&capture.fragment})
        disjoint(b->address,b->words.size()*4);
    disjoint(program.header_address,program.header.size());
    disjoint(program.code_address,program.code.size());
    disjoint(map.address,map.bytes.size());
    disjoint(source.address,source.bytes.size());
    disjoint(constants.address(),12);

    // S_BUFFER_LOAD_DWORDX2 at byte 0 and DWORD at byte 8. The unused
    // fourth word may already be part of the next packed register table.
    const auto [width,count] = constants.load<2>(0,memory);
    const Word first = constants.load<1>(8,memory)[0];
    const auto inverse = reciprocal(width);
    const Address end = Address(width)*count;
    if (!count || count > map.records || end > source.records || first >= end ||
        grid.x != (end-first+63)/64)
        throw Error{"invalid_scatter_bounds",at};
    Plan result{{output.address,output.bytes.size()},source.bytes,output.bytes,{}};
    std::vector<bool> used(output.records / width);
    for (Word t = first; t < first+grid.x*64; ++t) {
        const Word q = quotient(t,width,inverse);
        if (q >= count || (t != first && t%width)) continue;
        Word index;
        std::memcpy(&index,map.bytes.data()+size_t(q)*4,4);
        if (index >= used.size()) throw Error{"invalid_scatter_index",at};
        if (used[index]) throw Error{"duplicate_scatter_index",at};
        used[index] = true;
        const auto skip = t%width;
        result.runs.push_back({size_t(t)*16,(size_t(index)*width+skip)*16,size_t(width-skip)*16});
    }
    return result;
}

inline Plan validate(const SubmissionCapture& capture, const GridStep& grid,
                     std::span<const Snapshot> memory) try {
    const auto program = bind_indexed_program(capture.resources,grid);
    if (program.entry != program.code_address || program.code.size() != 512 ||
        runtime::live_profile::scoped_shader_key(program.code) != key)
        throw Error{"unsupported_scatter_kernel",grid.offset};
    for (const auto& [base,data] : {std::pair{program.header_address,program.header},
                                   std::pair{program.code_address,program.code}})
        if (!std::ranges::equal(data,resource_range(base,data.size(),memory)))
            throw Error{"changed_scatter_program",grid.offset,base,data.size()};
    return plan(capture,grid,memory,program);
} catch (Error& e) {
    e.offset = grid.offset;
    throw;
}
}

inline Resource indexed_scatter(const SubmissionCapture& capture, const GridStep& grid,
                                std::span<const Snapshot> current) {
    return indexed_scatter_detail::validate(capture,grid,current).stage();
}

inline BufferRange indexed_scatter_extent(const SubmissionCapture& capture, const GridStep& grid,
                                          std::span<const Snapshot> initial) {
    return indexed_scatter_detail::validate(capture,grid,initial).output;
}
}
