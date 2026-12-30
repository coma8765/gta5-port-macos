#pragma once
#include "runtime/agc_submission.hpp"
#include "services/scoped_map.hpp"
#include <cstring>
#include "scoped_delayed_grid.hpp"
#include <optional>
#include <span>
#include <vector>

namespace ps5::runtime::live_profile {

// AnyPS5 Submission.cpp copySegment. Function zero takes the first arm.
// Restrict this reducer to a terminal chain with no alternate destination.
// Payload words are never searched for opcodes. Each segment must end at a
// complete packet, even when the following segment would fill a short one.
class IndexedCommandChain {
    struct Segment { size_t first, count; gpu::WordBuffer physical; };
    std::vector<Segment> segments;
    gpu::WordBuffer logical;
    uint64_t generation{};
    uint64_t descriptor{};
    static constexpr uint32_t jump = 0xc00c3f00;
    static bool terminal(std::span<const uint32_t> words, size_t first) {
        for (size_t i=0; i<words.size();) {
            const auto h=words[i];
            const auto n=2+((h>>16)&0x3fffu);
            auto fail=[&] { throw gpu::Error{"invalid_indexed_segment",first+i,0,0,"packet",h}; };
            if (h>>30!=3 || n>words.size()-i) fail();
            if (h==jump) {
                const auto p=words.subspan(i,n);
                if (i+n!=words.size() || p[1]!=1 || p[4] || p[5] || p[6] || p[7] ||
                    !p[10] || p[10]>0xfffff || p[11] || p[12] || p[13]) fail();
                return true;
            }
            i+=n;
        }
        return false;
    }
    static void read(cpu::Engine& engine,const services::ScopedMap& mappings,
                     uint64_t address,size_t first,std::span<uint32_t> words) {
        const auto n=words.size_bytes();
        if (!mappings.gpu_readable(engine,address,n) ||
            engine.memory().read(address,{reinterpret_cast<uint8_t*>(words.data()),n})!=cpu::CopyResult::ok)
            throw gpu::Error{"unreadable_indexed_segment",first,address,n,"packet"};
    }
    IndexedCommandChain() = default;
public:
    bool overlaps(uint64_t address,size_t bytes) const {
        for (const auto& segment:segments) {
            const auto& p=segment.physical;
            if (address>=p.address ? address-p.address<p.words.size()*4 : p.address-address<bytes)
                return true;
        }
        return false;
    }
    const gpu::WordBuffer& commands() const { return logical; }
    const gpu::WordBuffer& root() const { return segments.front().physical; }
    // PS5S validates disjoint ranges against the logical buffer. Check the
    // physical segments as well, including the jump omitted from PS5S.
    void validate_inputs(const gpu::SubmissionCapture& capture) const {
        if (capture.commands != logical)
            throw gpu::Error{"invalid_indexed_segment_root",0};
        auto check = [&](uint64_t address, size_t bytes) {
            if (bytes && overlaps(address,bytes))
                throw gpu::Error{"indexed_segment_input_alias",0,address,bytes,"resource"};
        };
        for (const auto* stage : {&capture.vertex,&capture.fragment})
            check(stage->address,stage->words.size()*4);
        for (const auto& resource : capture.resources)
            check(resource.address,resource.bytes.size());
    }

    // The link must join a packet-aligned event group to its own complete
    // restore and scratch. The indexed planner validates all later work,
    // including physical scratch labels and the final release.
    std::span<const uint32_t> independent_link() const {
        const size_t split=segments.front().count;
        if (segments.size()==2) {
            const auto words=std::span(logical.words);
            // Both segments have already passed terminal() independently.
            for (size_t i=0; i<split; i+=2+((words[i]>>16)&0x3fff)) {
                const auto barrier=scoped_detail::indexed_barrier(words.subspan(i));
                if (barrier.end && i+barrier.restore==split)
                    return std::span(root().words).subspan(split,14);
            }
        }
        throw gpu::Error{"unsupported_indexed_segment_route",split};
    }

    // Compiler-only view. Keep the original terminal packet separate from
    // PS5S so its physical scratch location is checked without rewriting
    // either the logical command bytes or their authenticated digest.
    static IndexedCommandChain compiler_tail(const gpu::WordBuffer& joined,
                                              std::span<const uint32_t> link) {
        const auto& w=joined.words;
        auto fail=[] { throw gpu::Error{"invalid_indexed_compiler_tail",0}; };
        if (link.size()!=14 || link.front()!=jump || !terminal(link,0) || !link[10] || link[10]>=w.size() ||
            w.size()>gpu::max_submission_words-14) fail();
        const size_t at=w.size()-link[10];
        const uint64_t next=link[8] | (uint64_t(link[9])<<32);
        const size_t bytes=link[10]*4;
        if (!next || next%4 || next>(uint64_t{1}<<48)-bytes ||
            !joined.address || joined.address%4 || joined.address>(uint64_t{1}<<48)-(at+14)*4) fail();
        gpu::WordBuffer parent{joined.address,{w.begin(),w.begin()+at}};
        if (terminal(parent.words,0) || terminal(std::span(w).subspan(at),at)) fail();
        parent.words.insert(parent.words.end(),link.begin(),link.end());
        IndexedCommandChain result;
        result.logical=joined;
        result.segments.push_back({0,at,std::move(parent)});
        if (result.overlaps(next,bytes)) fail();
        result.segments.push_back({at,link[10],{next,{w.begin()+at,w.end()}}});
        (void)result.independent_link();
        return result;
    }
    // Never synthesize an address from the concatenated stream. In
    // particular, a scratch sequence cannot straddle a segment boundary.
    uint64_t address(size_t offset,size_t count) const {
        for (const auto& s:segments)
            if (offset>=s.first && offset-s.first<s.count && count && count<=s.count-(offset-s.first))
                return s.physical.address+4*(offset-s.first);
        throw gpu::Error{"invalid_indexed_segment_span",offset};
    }
    void verify(cpu::Engine& engine,const services::ScopedMap& mappings,uint64_t packet) const {
        if (!descriptor || packet!=descriptor || mappings.generation()!=generation)
            throw gpu::Error{"stale_indexed_segment_owner",0};
        for (const auto& segment:segments) {
            const auto& p=segment.physical;
            if (!mappings.gpu_readable(engine,p.address,p.words.size()*4))
                throw gpu::Error{"unreadable_indexed_segment",segment.first};
        }
        verify_bytes(engine);
    }
    void verify_bytes(cpu::Engine& engine) const {
        std::vector<uint32_t> words;
        for (const auto& segment:segments) {
            const auto& p=segment.physical;
            words.resize(p.words.size());
            if (!engine.gpu_readable(p.address,words.size()*4) ||
                engine.memory().read(p.address,{reinterpret_cast<uint8_t*>(words.data()),words.size()*4})!=cpu::CopyResult::ok ||
                words!=p.words)
                throw gpu::Error{"stale_indexed_segment",segment.first,p.address,words.size()*4,"packet"};
        }
    }
    static std::optional<IndexedCommandChain> capture(cpu::Engine& engine,
            const services::ScopedMap& mappings, const gpu::SubmissionCapture& input, uint64_t packet) {
        const auto& root=input.commands;
        if (root.words.size()<14 || root.words[root.words.size()-14]!=jump) return {};
        if (root.words.size()>gpu::max_submission_words)
            throw gpu::Error{"indexed_segment_limit",0};
        if (!terminal(root.words,0)) return {};
        if (!packet || packet%8 || packet>UINT64_MAX-16 || input.origin!=gpu::Origin::live ||
            input.queue_id!=1 || !input.resources.empty() || !input.vertex.words.empty() ||
            !input.fragment.words.empty()) throw gpu::Error{"invalid_indexed_segment_root",0};
        validate_agc_submission(engine,input,packet);
        if (!mappings.gpu_readable(engine,root.address,root.words.size()*4))
            throw gpu::Error{"unreadable_indexed_segment",0};
        IndexedCommandChain chain;
        chain.generation=mappings.generation();
        chain.descriptor=packet;
        chain.logical.address=root.address;
        size_t remaining=gpu::max_submission_words;
        auto segment=root;
        while (true) {
            const auto first=chain.logical.words.size();
            const auto& w=segment.words;
            if (w.empty() || w.size()>remaining) throw gpu::Error{"indexed_segment_limit",first};
            remaining-=w.size();
            const auto tail=terminal(w,first);
            const auto n=w.size()-(tail ? 14 : 0);
            chain.logical.words.insert(chain.logical.words.end(),w.begin(),w.begin()+n);
            uint64_t next=0;
            size_t count=0;
            if (tail) {
                next=w[n+8] | (uint64_t(w[n+9])<<32);
                count=w[n+10];
            }
            chain.segments.push_back({first,n,std::move(segment)});
            if (!tail) break;
            const size_t offset=first+n, bytes=count*4;
            if (chain.segments.size()>=9 || count>remaining)
                throw gpu::Error{"indexed_segment_limit",offset};
            if (!next || next%4 || next>(uint64_t{1}<<48)-bytes || chain.overlaps(next,bytes))
                throw gpu::Error{"invalid_indexed_segment_range",offset,next,bytes,"packet"};
            exclude_agc_descriptor(packet,next,bytes);
            segment.address=next;
            segment.words.resize(count);
            read(engine,mappings,next,offset,segment.words);
        }
        chain.verify(engine,mappings,packet);
        return chain;
    }
};
}
