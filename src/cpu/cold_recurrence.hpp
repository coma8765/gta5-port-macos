#pragma once

#include <cstdint>
#include <cstdio>
#include <iterator>

namespace ps5::cpu::cold {

// A recurrence is the gap between successive executions of the same
// backwards edge. It says nothing about equality of the intervening paths.
// Only aggregate buckets leave the owner. No per-forward-leaf trace.
class Recurrence {
public:
    enum Kind { direct, call, indirect, ret, checked, service, count };
private:
    static constexpr unsigned stride=61, capacity=512;
    struct Last {
        uint64_t pc{}, next{}, position{}, period{}, generation{};
        Kind kind{};
    } table[capacity]{};
    struct Histogram {
        uint64_t samples{}, same{}, b32{}, b128{}, b512{}, b4096{}, far{};
        uint64_t unseen{}, collision{}, gap8{}, gap16{}, gap32{}, gap64{}, gap128{},
                 gap256{}, gap1024{}, longer{}, mixed{}, helper{}, stable{}, stable_native_long{};
    } bins[count]{};
    uint64_t generation=1, backward{}, non_native{}, last_checked{}, last_service{};

    // Update one predecessor slot per backward edge. Sample statistics
    // only at multiples of the stride. Internally repeated self-edges
    // advance in constant time, including the last iteration of a batch.
    void record(Kind kind, uint64_t pc, uint64_t next, uint64_t entries, uint64_t times=1) {
        const auto slot=(pc^(pc>>12)^(next<<3)^(next>>9))&(capacity-1);
        auto& last=table[slot];
        const bool warm=last.generation==generation;
        const bool match=warm && last.pc==pc && last.next==next && last.kind==kind;
        const auto end=entries+non_native;
        const auto gap=end-(times-1)-last.position;
        const auto samples=(backward+times)/stride-backward/stride;
        if (samples) {
            auto& h=bins[kind];
            h.samples+=samples;
            const auto bytes=pc-next;
            auto& distance=!bytes?h.same:bytes<=32?h.b32:bytes<=128?h.b128:
                           bytes<=512?h.b512:bytes<=4096?h.b4096:h.far;
            distance+=samples;
            const bool first=(backward+1)%stride==0;
            if (first) {
                if (!warm) ++h.unseen;
                else if (!match) ++h.collision;
                else {
                    auto& bucket=gap<=8?h.gap8:gap<=16?h.gap16:gap<=32?h.gap32:
                                 gap<=64?h.gap64:gap<=128?h.gap128:gap<=256?h.gap256:
                                 gap<=1024?h.gap1024:h.longer;
                    ++bucket;
                    const bool mixed=last_checked>last.position, helper=last_service>last.position;
                    h.mixed+=mixed;
                    h.helper+=helper;
                    h.stable+=last.period==gap;
                    h.stable_native_long+=last.period==gap && gap>8 && !mixed && !helper;
                }
            }
            // Every further sampled position is adjacent to the preceding
            // self-edge. Position two may still lack a prior unit period.
            h.gap8+=samples-first;
            const bool second=times>=2 && (backward+2)%stride==0;
            h.stable+=samples-first-(second && !(match && gap==1));
        }
        backward+=times;
        last={pc,next,end,times>1?1:match?gap:0,generation,kind};
    }

public:
    void boundary() { ++generation; }
    void native(Kind kind, uint64_t pc, uint64_t next, uint64_t entries, uint64_t repeated) {
        if (repeated) record(direct,pc,pc,entries-1,repeated);
        if (next<=pc) record(kind,pc,next,entries);
    }
    void attempt(uint64_t pc, uint64_t next, uint64_t entries, uint64_t retired) {
        if (!retired) return;
        if (retired!=1) { boundary(); return; }
        last_checked=entries+(++non_native);
        if (next<=pc) record(checked,pc,next,entries);
    }
    void scalar(uint64_t pc, uint64_t next, uint64_t entries) {
        last_service=entries+(++non_native);
        if (next<=pc) record(service,pc,next,entries);
    }
    void report(uint64_t frame) const {
        std::fprintf(stderr,"ARM_COLD_RECURRENCE frame=%llu stride=%u backward=%llu samples=%llu\n",
                     frame,stride,backward,backward/stride);
        constexpr const char* names[]{"direct","call","indirect","ret","checked","service"};
        static_assert(std::size(names)==count);
        for (unsigned i=0;i<count;++i) {
            const auto& h=bins[i];
            if (!h.samples) continue;
            std::fprintf(stderr,"ARM_COLD_DISTANCE frame=%llu kind=%s samples=%llu self=%llu "
                "bytes32=%llu bytes128=%llu bytes512=%llu bytes4096=%llu farther=%llu "
                "unseen=%llu collision=%llu gap8=%llu gap16=%llu gap32=%llu gap64=%llu "
                "gap128=%llu gap256=%llu gap1024=%llu longer=%llu mixed=%llu helper=%llu "
                "stable=%llu stable_native_long=%llu\n",frame,names[i],h.samples,h.same,
                h.b32,h.b128,h.b512,h.b4096,h.far,h.unseen,h.collision,h.gap8,h.gap16,
                h.gap32,h.gap64,h.gap128,h.gap256,h.gap1024,h.longer,h.mixed,h.helper,
                h.stable,h.stable_native_long);
        }
    }
};
}
