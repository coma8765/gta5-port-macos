#pragma once

#include "../live/scoped_extra_inputs.hpp"
#include "gpu/shader/indexed_program.hpp"

#include <cstring>

namespace ps5::gpu {
// Layout selection only. Both kernels must still pass the ISA and
// independence checks below before either output can be used.
inline const GridStep* indexed_fill_peer(const IndexedQueue& queue, size_t i, const GridStep& first) {
    if (register_value(first.registers,0x2e13) != 0x90) return nullptr;
    if (i+1 < queue.steps.size())
        if (const auto* peer = std::get_if<GridStep>(&queue.steps[i+1])) return peer;
    throw Error{"invalid_indexed_fill_pair",first.offset};
}

namespace indexed_fills_detail {
struct Fill {
    BufferRange output, constants;
    IndexedProgram program;
    std::span<const uint8_t> prior, value;
    size_t stride;

    Resource stage() const {
        // AnyPS5 SpirvRuntimeBuffer.cpp: format 20 stores one R32_UINT
        // even for BUFFER_STORE_FORMAT_XYZW. Preserve every padding byte.
        Resource r{output.address,{prior.begin(),prior.end()}};
        for (size_t i = 0; i < output.bytes; i += stride)
            std::memcpy(r.bytes.data()+i,value.data(),4);
        return r;
    }
};

inline Word fill_register(const GridStep& grid, Word reg) {
    const auto v = register_value(grid.registers,0x2c00+reg);
    if (!v) throw Error{"missing_indexed_fill_register",grid.offset,0x2c00+reg,4};
    return *v;
}

inline IndexedProgram fill_program(const SubmissionCapture& capture, const GridStep& grid,
                                   std::span<const Snapshot> current, Word rsrc1, Word rsrc2) {
    const auto& words = capture.commands.words;
    const size_t at = grid.offset;
    if (at > words.size() || words.size()-at < 5 || words[at] != 0xc0031500 ||
        !grid.x || grid.y != 1 || grid.z != 1 || grid.control != 0x41 ||
        words[at+1] != grid.x || words[at+2] != grid.y || words[at+3] != grid.z || words[at+4] != grid.control)
        throw Error{"invalid_indexed_fill_grid",at};
    auto sh = [&](Word reg) { return fill_register(grid,reg); };
    for (Word reg = 0x2e04; reg <= 0x2e06; ++reg)
        if (register_value(grid.registers,reg).value_or(0)) throw Error{"invalid_indexed_fill_origin",at};
    if (sh(0x207) != 64 || sh(0x208) != 1 || sh(0x209) != 1 || sh(0x213) != rsrc2 || sh(0x212) != rsrc1)
        throw Error{"unsupported_indexed_fill_layout",at};
    const auto program = bind_indexed_program(capture.resources,grid);
    for (const auto& [base,data] : {std::pair{program.header_address,program.header},
                                   std::pair{program.code_address,program.code}})
        if (!std::ranges::equal(data,resource_range(base,data.size(),current)))
            throw Error{"changed_indexed_fill_program",at,base,data.size()};
    return program;
}

inline BufferRange fill_output(const GridStep& grid, std::span<const Snapshot> current,
                               std::span<const Word,4> user, bool vector) {
    const auto at = grid.offset;
    const Address base = user[0] | (Address(user[1]&65535)<<32);
    const Word stride = user[1]>>16;
    const Address records = Address(grid.x)*64;
    if (!base || base%4 || !stride || stride%4 || stride >= 0x4000 || (!vector && stride != 4) ||
        user[2] != records || records > max_submission_bytes/stride || user[3] != 0x14204)
        throw Error{"invalid_indexed_fill_buffer",at};
    const size_t size = records*stride;
    (void)resource_range(base,size,current);
    if (!std::ranges::any_of(current,[&](const Snapshot& s){return s.address == base && s.data.size() == size;}))
        throw Error{"invalid_indexed_fill_extent",at,base,size};
    return {base,size};
}

// Single V# variant. Four user SGPRs place group X in s4. Every lane
// writes one uint at (s4 << 6) + v0 with no other memory access.
inline Word inline_fill_word(const SubmissionCapture& capture, const GridStep& grid,
                             std::span<const Snapshot> current) try {
    const auto program = fill_program(capture,grid,current,0x402c0000,0x88);
    const Error invalid{"unsupported_indexed_fill_kernel",grid.offset};
    auto code = program.instructions();
    auto next = [&]() {
        if (code.size() < sizeof(Word)) throw invalid;
        Word word;
        std::memcpy(&word,code.data(),sizeof(word));
        code = code.subspan(sizeof(word));
        return word;
    };
    // V_LSHL_ADD_U32 v0,s4,6,v0 then V_MOV_B32 v1,constant.
    if (next() != 0xd7460000 || next() != (4u | (134u<<9) | (256u<<18))) throw invalid;
    const auto move = next();
    if ((move & ~511u) != 0x7e020200) throw invalid;
    const Word src = move & 511;
    Word value;
    if (src >= 128 && src <= 192) value = src-128;
    else if (src >= 193 && src <= 208) value = 192u-src;
    else if (src == 255) value = next();
    else throw invalid;
    // BUFFER_STORE_FORMAT_X v1,v0,s[0:3],0 idxen and S_ENDPGM.
    if (next() != 0xe0102000 || next() != 0x80000100 || next() != 0xbf810000) throw invalid;
    std::array<Word,4> user;
    for (Word i=0; i<user.size(); ++i) user[i] = fill_register(grid,0x240+i);
    const auto output = fill_output(grid,current,user,false);
    auto immutable = [&](Address address, size_t bytes) {
        if (bytes && (address < output.address ? output.address-address < bytes :
                                                address-output.address < output.bytes))
            throw Error{"indexed_fill_read_alias",grid.offset,address,bytes};
    };
    immutable(program.header_address,program.header.size());
    immutable(program.code_address,program.code.size());
    for (const auto* b : {&capture.commands,&capture.vertex,&capture.fragment})
        immutable(b->address,b->words.size()*4);
    return value;
} catch (Error& e) {
    e.offset = grid.offset;
    throw;
}

inline Fill resolve(const SubmissionCapture& capture, const GridStep& grid,
                    std::span<const Snapshot> current, bool vector) try {
    namespace live = runtime::live_profile;
    const size_t at = grid.offset;
    const auto program = fill_program(capture,grid,current,vector ? 0x402c0081u : 0x402c0040u,0x90);
    std::array<Word,live::scoped_extra_words> prefix;
    const size_t bytes = std::min(sizeof(prefix),program.instructions().size());
    std::memcpy(prefix.data(),program.instructions().data(),bytes);
    const auto code = std::span(prefix).first(bytes/4);
    using Kind = live::ScopedExtraKernel;
    if (live::decode_scoped_extra(code) != (vector ? Kind::buffer_xyzw : Kind::buffer_x))
        throw Error{"unsupported_indexed_fill_kernel",at};
    std::array<Word,8> user;
    for (Word i = 0; i < user.size(); ++i) user[i] = fill_register(grid,0x240+i);
    const auto input = live::scoped_extra_input(code,user);
    if (!input || input->bytes != (vector ? 16u : 4u)) throw Error{"invalid_indexed_fill_input",at};
    const auto output = fill_output(grid,current,std::span(user).first<4>(),vector);
    return {output,*input,program,resource_range(output.address,output.bytes,current),
            resource_range(input->address,input->bytes,current),user[1]>>16};
} catch (Error& e) {
    e.offset = grid.offset;
    throw;
}

// Two independent launches can consume one acquired version. No launch
// may observe writes from its peer or change already decoded state.
inline std::array<Fill,2> pair(const SubmissionCapture& capture, const GridStep& first,
                               const GridStep& second, std::span<const Snapshot> memory) {
    if (first.offset >= second.offset) throw Error{"invalid_indexed_fill_pair",second.offset};
    std::array fills{resolve(capture,first,memory,false),resolve(capture,second,memory,true)};
    auto overlaps = [](BufferRange a, BufferRange b) {
        return a.bytes && b.bytes && (a.address < b.address ? b.address-a.address < a.bytes
                                                           : a.address-b.address < b.bytes);
    };
    if (overlaps(fills[0].output,fills[1].output))
        throw Error{"indexed_fill_write_alias",second.offset};
    auto immutable = [&](BufferRange input) {
        for (size_t i = 0; i < fills.size(); ++i)
            if (overlaps(fills[i].output,input))
                throw Error{"indexed_fill_read_alias",i ? second.offset : first.offset,input.address,input.bytes};
    };
    for (const auto& f : fills) {
        immutable(f.constants);
        immutable({f.program.header_address,f.program.header.size()});
        immutable({f.program.code_address,f.program.code.size()});
    }
    for (const auto* b : {&capture.commands,&capture.vertex,&capture.fragment})
        immutable({b->address,b->words.size()*4});
    bool found_first = false, found_second = false;
    for (const auto& p : inspect({capture.commands.words,memory}, RegisterTables::indexed)) {
        if (!p.pairs.empty()) immutable({p.address,p.pairs.size()*4});
        if (p.offset == first.offset) found_first = true;
        if (p.offset == second.offset) found_second = true;
        if (first.offset < p.offset && p.offset < second.offset && p.opcode != 0x63 && p.opcode != 0x76)
            throw Error{"invalid_indexed_fill_pair",p.offset};
    }
    if (!found_first || !found_second) throw Error{"invalid_indexed_fill_pair",second.offset};
    return fills;
}
}

inline std::array<Resource,2> indexed_fills(const SubmissionCapture& capture, const GridStep& first,
        const GridStep& second, std::span<const Snapshot> current) {
    const auto pair = indexed_fills_detail::pair(capture,first,second,current);
    return {pair[0].stage(),pair[1].stage()};
}

inline std::array<BufferRange,2> indexed_fill_extents(const SubmissionCapture& capture, const GridStep& first,
        const GridStep& second, std::span<const Snapshot> initial) {
    const auto pair = indexed_fills_detail::pair(capture,first,second,initial);
    return {pair[0].output,pair[1].output};
}
}
