#pragma once

#include "gpu/indexed_sampler_constants.hpp"
#include <cstring>

#include "gpu/submission.hpp"

namespace ps5::gpu {
inline std::optional<BufferRange> mesh_vertex_range(const std::array<Word,4>& v) {
    const Address base = v[0] | (Address(v[1] & 65535) << 32);
    const uint64_t bytes = uint64_t(v[2])*16;
    if (v[3]!=0x5204 || v[1]>>16!=16 || !base || base%4 || !bytes ||
        bytes>max_submission_bytes || base>(Address{1}<<48)-bytes) return {};
    return BufferRange{base,size_t(bytes)};
}

// Observe only loads rooted in the registered merged program's user SGPRs.
// Walk the fall-through side of an EXECZ guard up to its join. This plans
// possible reads, never branch outcomes or GPU execution. Stop on an
// unfamiliar instruction rather than searching for load-like words.
template<class Read>
void mesh_scalar_reads(std::span<const Word> code, std::span<const Word> users, Read read) {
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
    size_t end = std::min<size_t>(code.size(), 128);
    for (size_t pc = 0; pc < end;) {
        const Word x = code[pc++];
        if (!(x >> 31)) {
            // V_ADD_NC_U32 with a register operand.
            if ((x>>25)==37 && (x&511)<128) continue;
            if ((x>>25)==62 && (x&511)==249) return; // SDWA can replace a scalar pair.
            const auto n = sampler_detail::vector_words(x);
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
        if ((x >> 16) == 0xbf8c) {
            if (!(x & 0x3f00)) pending.reset();
            continue;
        }
        if ((x >> 26) == 0x3d) {
            if (pc == end || (x & 0x3e000)) return;
            const Word y = code[pc++], op = (x>>18)&255;
            const Word base = (x&63)*2, dst = (x>>6)&127, offset = y>>25;
            const Word width = 1u << (op&7);
            // AnyPS5 7251c7a8 RdnaMemoryOpDecoder.cpp: S_BUFFER_LOAD_DWORD
            // through X16 are opaque here. Invalidate every destination,
            // including selector provenance, without following a buffer.
            if ((op > 2 && (op < 8 || op > 12)) || dst+width > 106) return;
            for (Word i=dst; i<dst+width; ++i) if (pending[i]) return;
            if (op < 8) {
                if (base < 8 || base+2 > users.size()+8 || !original[base] ||
                    !original[base+1] || (y&0x1ffffff)) return;
                const Address address = users[base-8] | (Address(users[base-7]) << 32);
                Word delta = 0;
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
                                                          *values[dst+2],*values[dst+3]});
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
        if ((x>>16)==0xe004) {
            if (pc == end) return;
            ++pc;
            continue;
        }
        if ((x>>30)!=2) return; // unhandled wide encoding
        const Word op=(x>>23)&127, dst=(x>>16)&127, a=x&255, b=(x>>8)&255;
        if (op==126 && (dst==6 || dst==13) && a!=255 && b!=255) continue;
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
            op!=39 && op!=41 && op!=49) return;
        if (a==255 || b==255) {
            if (pc==end) return;
            ++pc;
        }
        const Word width = (op==11 || op==37 || op==41) ? 2 : 1;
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
