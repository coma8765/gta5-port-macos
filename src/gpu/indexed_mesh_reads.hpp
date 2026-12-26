#pragma once

#include "gpu/indexed_sampler_constants.hpp"
#include <cstring>
#include <map>

#include "gpu/submission.hpp"

namespace ps5::gpu {
enum class MeshReadPolicy { automatic, indexed };

inline std::optional<BufferRange> mesh_vertex_range(
    const std::array<Word,4>& v, MeshReadPolicy policy = MeshReadPolicy::automatic) {
    const Address base = v[0] | (Address(v[1] & 65535) << 32);
    const Word stride = v[1]>>16;
    if (stride!=16 && !(policy==MeshReadPolicy::indexed && (stride==8 || stride==64))) return {};
    const uint64_t bytes = uint64_t(v[2])*stride;
    if (v[3]!=0x5204 || !base || base%4 || !bytes ||
        bytes>max_submission_bytes || base>(Address{1}<<48)-bytes) return {};
    return BufferRange{base,size_t(bytes)};
}

inline std::optional<BufferRange> indexed_mesh_merged_buffer(std::span<const Word> d) {
    if (d.size()!=4 || d[3]!=0x4dfac || d[1]>>16!=16 || !d[2]) return {};
    const Address base = d[0] | (Address(d[1]&65535)<<32);
    const uint64_t bytes = uint64_t(d[2])*16;
    if (!base || base%4 || bytes>max_submission_bytes || base>(Address{1}<<48)-bytes) return {};
    return BufferRange{base,size_t(bytes)};
}

// DrawDecode.cpp InitializeMerged places the optional merged pointer in
// s[0:1]. Follow only the taken EXECZ edge from the front prologue, not
// a linear search for load words in the skipped export code. Both SMEM
// loads must address adjacent complete V# records from this original pair.
template<class Read>
bool indexed_mesh_merged_reads(std::span<const Word> code, Address pointer, Read read) {
    if (!pointer || pointer%4 || pointer>(Address{1}<<48)-48) return false;
    code = code.first(std::min<size_t>(code.size(),1536));
    size_t pc = 0;
    bool joined = false;
    while (pc<code.size()) {
        const Word x = code[pc++];
        const auto hi = x>>16;
        if (hi==0xbfa0 || x==0xbf800000 || hi==0xbf8c) continue;
        if (!joined) {
            // BFM_B64 EXEC, scalar compare and conditional EXEC setup.
            if ((hi==0x92fe || hi==0xbf0d) && (x&255)!=255 && ((x>>8)&255)!=255) continue;
            if (hi==0xbefe && ((x>>8)&255)==6 && (x&255)!=255) continue;
            const auto distance = x&65535;
            if (hi!=0xbf88 || !distance || distance>=code.size()-pc) return false;
            pc+=distance;
            joined=true;
            continue;
        }
        // RdnaScalarOpDecoder and RdnaVectorOpDecoder: the second
        // prologue can update EXEC, a scalar temporary or a VGPR only.
        if (hi==0xbefe && ((x>>8)&255)==4 && (x&255)!=255) continue;
        if ((x>>23)==0x127 && (hi&127)>=2 && (hi&127)<106) { // S_BFE_U32
            if ((x&255)==255 || ((x>>8)&255)==255) ++pc;
            continue;
        }
        if ((x>>23)==0x160 && (hi&127)>=2) continue; // S_MOVK_I32
        if (hi==0xd765) { // V_MBCNT_LO_U32_B32
            if (pc==code.size()) return false;
            const auto y = code[pc++];
            if ((y&511)==255 || ((y>>9)&511)==255 || y>>18) return false;
            continue;
        }
        if ((x>>25)==63 && ((x>>9)&255)==1 && (x&511)<=208) continue; // V_MOV_B32
        // S_LOAD_DWORDX8 s[8:15], s[0:1], 0 then X4 s[16:19], s[0:1], 32.
        if (x!=0xf40c0200 || code.size()-pc<3 || code[pc]!=0xfa000000 ||
            code[pc+1]!=0xf4080400 || code[pc+2]!=0xfa000020) return false;
        return read(pointer,48).size()==48;
    }
    return false;
}

// Observe only loads rooted in the registered merged program's user SGPRs.
// Walk the fall-through side of an EXECZ guard up to its join. This plans
// possible reads, never branch outcomes or GPU execution. Stop on an
// unfamiliar instruction rather than searching for load-like words.
template<class Read>
void mesh_scalar_reads(std::span<const Word> code, std::span<const Word> users, Read read,
                       MeshReadPolicy policy = MeshReadPolicy::automatic) {
    const bool indexed = policy == MeshReadPolicy::indexed;
    if (users.size() > 32) return;
    std::array<std::optional<Word>,108> values{};
    std::bitset<108> original, pending, masked, table_offset;
    for (size_t i = 0; i < users.size(); ++i) original.set(i+8);
    auto invalidate = [&](Word dst, Word width) {
        for (Word i = dst; i < dst+width && i < values.size(); ++i) {
            original.reset(i);
            masked.reset(i);
            table_offset.reset(i);
            values[i].reset();
        }
    };
    // Linear sweep of forward, acyclic blocks only. An earlier edge
    // can bypass a wait or a selector derivation. At a join union the
    // outstanding loads and discard all derived constants. Original
    // user provenance only decreases, including across alternative paths.
    std::map<size_t,std::bitset<108>> joins;
    code = code.first(std::min<size_t>(code.size(), indexed ? 1536 : 128));
    size_t end = code.size();
    for (size_t pc = 0; pc < end;) {
        if (!joins.empty()) {
            auto it = joins.begin();
            if (it->first < pc) return; // branch into a payload
            if (it->first == pc) {
                pending |= it->second;
                joins.erase(it);
                values.fill(std::nullopt);
                masked.reset();
                table_offset.reset();
            }
        }
        const Word x = code[pc++];
        if (!(x >> 31)) {
            // V_ADD_NC_U32 with a register operand.
            if ((x>>25)==37 && (x&511)<128) continue;
            if ((x>>25)==62 && (x&511)==249) {
                // RdnaVectorOpDecoder::decodeVopcSdwaFields. An explicit
                // scalar mask replaces the default VCC pair.
                const auto op = (x>>17)&255;
                if (!indexed || pc==end || (op!=128 && op!=4 && op!=5)) return;
                const Word y = code[pc++];
                invalidate(y&0x8000 ? (y>>8)&127 : 106,2);
                continue;
            }
            const auto n = (indexed && (x>>25)==62 && ((x>>17)&255)==5 &&
                            (x&511)<=208) ? 1 : sampler_detail::vector_words(x,indexed);
            if (!n || n-1 > end-pc) return;
            pc += n-1;
            if ((x >> 25) == 62) invalidate(106,2);
            continue;
        }
        if ((x >> 16) == 0xbfa0 || x == 0xbf800000) continue;
        if ((x >> 16) == 0xbf88) {
            const Word distance = x & 0xffff;
            if (!distance || distance >= 32768 || distance >= code.size()-pc) return;
            end = std::min(end,pc+distance);
            continue;
        }
        if (indexed && (x>>16 == 0xbf82 || x>>16 == 0xbf84 || x>>16 == 0xbf86)) {
            const Word distance = x&0xffff;
            if (!distance || distance >= end-pc) return;
            // Do not consume dead fall-through bytes after an unconditional
            // jump. Continue only at a known destination from a prior branch.
            if (x>>16 == 0xbf82 && !joins.contains(pc)) return;
            joins[pc+distance] |= pending;
            continue;
        }
        if ((x >> 16) == 0xbf8c) {
            if (!(x & 0x3f00)) pending.reset();
            continue;
        }
        if ((x >> 26) == 0x3d) {
            if (pc == end || (x & 0x3e000)) return;
            if (!joins.empty() && joins.begin()->first == pc) return;
            const Word y = code[pc++], op = (x>>18)&255;
            const Word base = (x&63)*2, dst = (x>>6)&127, offset = y>>25;
            const Word width = 1u << (op&7);
            // AnyPS5 7251c7a8 RdnaMemoryOpDecoder.cpp: S_BUFFER_LOAD_DWORD
            // through X16 are opaque here. Invalidate every destination,
            // including selector provenance, without following a buffer.
            const bool vcc = indexed && op >= 8 && dst == 106 && width <= 2;
            if ((op > 2 && (op < 8 || op > 12)) || (!vcc && dst+width > 106)) return;
            for (Word i=dst; i<dst+width; ++i) if (pending[i]) return;
            if (op < 8) {
                if (base < 8 || base+2 > users.size()+8 || !original[base] ||
                    !original[base+1]) return;
                // SMEM signed 21-bit byte displacement. Permit only a
                // single nonnegative selector within the first 32 dwords.
                const Word immediate = y&0x1ffffff;
                if (immediate && (!indexed || width!=1 || offset!=125 || immediate>124)) return;
                if (indexed && (offset == 125 ? width != 1 :
                    width != 4 || offset >= 108 || !table_offset[offset])) return;
                const Address address = users[base-8] | (Address(users[base-7]) << 32);
                Word delta = immediate;
                if (offset != 125) {
                    if (offset >= values.size() || pending[offset] || !values[offset]) return;
                    delta = *values[offset];
                }
                if (!address || address%4 || delta%4 ||
                    address > (Address{1}<<48)-delta-width*4) return;
                const auto data = read(address+delta,width*4);
                if (data.size() != width*4) return;
                const bool descriptor = width==4 && offset<108 && table_offset[offset];
                invalidate(dst,width);
                for (Word i=0; i<width; ++i) {
                    Word v;
                    std::memcpy(&v,data.data()+4*i,4);
                    values[dst+i] = v;
                }
                // Only follow V# records selected via (selector & 31) << 4.
                // read() may coalesce the source snapshot. Copy all words first.
                if (descriptor) {
                    const auto range = mesh_vertex_range({*values[dst],*values[dst+1],
                                                          *values[dst+2],*values[dst+3]},policy);
                    if (range) read(range->address,range->bytes);
                }
            } else invalidate(dst,width);
            for (Word i=dst; i<dst+width; ++i) pending.set(i);
            continue;
        }
        // Vector-only extended operations and buffer loads have no scalar destination.
        if ((x>>16)==0xd765 || (x>>16)==0xd766 || (x>>16)==0xd501 || (x>>16)==0xd746) {
            if (pc == end) return;
            const Word y=code[pc++];
            for (Word shift : {0u,9u,18u}) if (((y>>shift)&511)==255) return;
            continue;
        }
        if (indexed && ((x>>16)==0xd541 || (x>>16)==0xd51f || (x>>16)==0xd54a ||
                        (x>>16)==0xd76d || (x>>16)==0xd569)) {
            if (pc==end) return;
            const auto y = code[pc++];
            if ((y&511)==255 || ((y>>9)&511)==255 || ((y>>18)&511)==255) {
                if (pc==end) return;
                ++pc;
            }
            continue;
        }
        if ((x>>16)==0xe004 || (indexed && ((x>>16)==0xe008 || (x>>16)==0xe00c))) {
            if (pc == end) return;
            ++pc;
            continue;
        }
        if ((x>>30)!=2) return; // unhandled wide encoding
        const Word op=(x>>23)&127, dst=(x>>16)&127, a=x&255, b=(x>>8)&255;
        if (op==126 && (dst==6 || dst==13 || (indexed && dst==8)) && a!=255 && b!=255) continue;
        if (op==125 && (b==3 || b==6)) {
            if (a==255) {
                if (pc==end) return;
                ++pc;
            }
            if (dst<pending.size() && pending[dst]) return;
            invalidate(dst,b==3 ? 1 : 2);
            continue;
        }
        if (op!=10 && op!=11 && op!=14 && op!=16 && op!=30 && op!=37 &&
            op!=39 && op!=41 && op!=49 && !(indexed && (op==15 || op==36))) return;
        if (a==255 || b==255) {
            if (pc==end) return;
            ++pc;
        }
        const Word width = (op==11 || op==15 || op==37 || op==41) ? 2 : 1;
        for (Word i=dst; i<dst+width && i<values.size(); ++i) if (pending[i]) return;
        std::optional<Word> derived;
        if (a<values.size() && !pending[a] && values[a] && b>=128 && b<=192) {
            if (op==14) derived = *values[a] & (b-128);
            if (op==30) derived = *values[a] << ((b-128)&31);
        }
        const bool selected = derived && op==30 && b==132 && masked[a];
        invalidate(dst,width);
        if (dst<values.size()) {
            values[dst]=derived;
            masked[dst]=derived && op==14 && b==159;
            table_offset[dst]=selected;
        }
    }
}
}
