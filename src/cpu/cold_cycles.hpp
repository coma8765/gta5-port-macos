#pragma once

#include "cold_profile.hpp"
#include <algorithm>

namespace ps5::cpu::cold {

// Trace only. Two adjacent identical paths ending at the same head prove a
// repetition. The ring owns no executable pointers, grants or guest bytes.
class CycleProfile {
public:
    enum Trait : uint16_t {
        read=1, write=2, vector=4, lea=8, transfer=16, branch=32, flags=64,
        live=128, other_cc=256, eligible=512, split=1024, unaligned=2048,
        fallback=4096, helper=8192, stack=16384
    };
    CycleProfile(unsigned threshold, unsigned max_insns) : warmup(threshold-1), max_insns(max_insns) {}
private:
    static constexpr unsigned depth=8, mask=2*depth-1;
    const unsigned warmup, max_insns;
    enum Shape { existing, registers, address, one_read, reads, stores, simd, flag_input,
                 condition, control, checked, service, cut, no_flags, count };
    struct Totals {
        uint64_t runs{}, laps{}, hot{}, one{}, two{}, three_four{}, native{}, charges{},
                 calls{}, ticks{}, loads{}, stores{}, vectors{}, flags{}, live{}, other_cc{},
                 branches{}, transfers{}, stack{}, unaligned{}, wide{};
    } groups[count]{};
    struct Step {
        uint64_t pc{};
        unsigned traits{}, charges{};
        bool operator==(const Step&) const = default;
    } ring[2*depth]{};
    // Stable pointers into the profile's normalized form table. Consult
    // this side array only for a retired checked step, never a retry.
    struct Cost {
        CheckedProfile::Totals* group{};
        uint64_t calls{}, ticks{};
    } costs[2*depth]{}, pending{};
    unsigned cursor{}, valid{}, gap{}, span{};
    uint64_t expected{}, retry_pc{}, streak{};
    uint64_t native_steps{}, checked_steps{}, attempts{}, empty{}, helpers{}, services{},
             to_checked{}, to_native{}, adjacent{}, backward{}, open{}, unmatched{}, overlap{},
             laps{}, events{}, discontinuities{}, bulk{};

    const Step& previous(unsigned i) const { return ring[(cursor-1-i)&mask]; }

    // One observation per completed native invocation, even for an
    // internally repeated loop. Each row partitions invocations independently.
    // This bounds possible joins, without assuming operands can share a grant.
    struct Runs {
        uint64_t bins[8]{}, excluded{}, ram{}, stores{}, vectors{}, charges{};
        unsigned length{};
        void add(bool accept, unsigned traits, uint64_t instructions) {
            if (!accept) { ++excluded; length=0; return; }
            ++bins[length++];
            if (length==8) length=0;
            ram+=bool(traits&(read|write));
            stores+=bool(traits&write);
            vectors+=bool(traits&vector);
            charges+=instructions;
        }
        void report(uint64_t frame, const char* kind) const {
            std::fprintf(stderr,"ARM_COLD_LINEAR frame=%llu kind=%s excluded=%llu "
                "ram=%llu stores=%llu vectors=%llu charges=%llu "
                "one=%llu two=%llu three=%llu four=%llu five=%llu six=%llu seven=%llu eight=%llu\n",
                frame,kind,excluded,ram,stores,vectors,charges,
                bins[0],bins[1],bins[2],bins[3],bins[4],bins[5],bins[6],bins[7]);
        }
    } plain, linear, terminal;

    void cut_run() { plain.length=linear.length=terminal.length=0; }

    void reset() {
        cut_run();
        valid=gap=span=0;
        expected=streak=0;
        pending={};
    }

    static Shape shape(unsigned traits, unsigned loads, unsigned branches) {
        if (traits&helper) return service;
        if (traits&fallback) return checked;
        if (traits&split) return cut;
        if ((traits&(stack|transfer)) || branches!=1) return control;
        if (traits&vector) return simd;
        if (traits&write) return stores;
        if (traits&eligible) return existing;
        if (traits&live) return flag_input;
        if (traits&other_cc) return condition;
        if (!(traits&flags)) return no_flags;
        if (loads) return loads==1 ? one_read : reads;
        return traits&lea ? address : registers;
    }

    // A weighted lap cannot share any step with a previously credited one.
    // This excludes rotations and repeated suffixes of a longer cycle.
    [[gnu::noinline]] void close(uint64_t head, uint64_t times) {
        backward+=times;
        unsigned n=0;
        while (n<std::min(valid,depth) && previous(n).pc!=head) ++n;
        if (n==std::min(valid,depth)) { open+=times; return; }
        ++n;
        if (n>gap) { overlap+=times; return; }
        if (valid<2*n) { unmatched+=times; return; }
        for (unsigned i=0;i<n;++i)
            if (previous(i)!=previous(n+i)) { unmatched+=times; return; }

        unsigned traits{}, loads{}, branches{}, charges{}, native{};
        for (unsigned i=0;i<n;++i) {
            const auto& step=previous(i);
            traits|=step.traits;
            loads+=!!(step.traits&read);
            branches+=!!(step.traits&branch);
            charges+=step.charges;
            native+=!(step.traits&(fallback|helper));
        }
        auto& t=groups[shape(traits,loads,branches)];
        if (n!=span || n!=gap) { ++t.runs; streak=1; }
        // Lap one establishes a baseline. Only the timing of admission
        // matches C9 here. This observation never requests promotion.
        const auto early=streak<warmup ? std::min<uint64_t>(times,warmup-streak) : 0;
        t.hot+=times-early;
        streak+=times;
        span=n;
        gap=0;
        laps+=times;
        events+=times*n;
        t.laps+=times;
        t.one+=times*(n==1);
        t.two+=times*(n==2);
        t.three_four+=times*(n==3 || n==4);
        t.native+=times*native;
        t.charges+=times*charges;
        t.loads+=times*loads;
        t.branches+=times*branches;
        t.stores+=times*bool(traits&write);
        t.vectors+=times*bool(traits&vector);
        t.flags+=times*bool(traits&flags);
        t.live+=times*bool(traits&live);
        t.other_cc+=times*bool(traits&other_cc);
        t.transfers+=times*bool(traits&transfer);
        t.stack+=times*bool(traits&stack);
        t.unaligned+=times*bool(traits&unaligned);
        t.wide+=times*(charges>max_insns);
        if (traits&fallback) for (unsigned i=0;i<n;++i) {
            if (!(previous(i).traits&fallback)) continue;
            const auto& c=costs[(cursor-1-i)&mask];
            t.calls+=c.calls;
            t.ticks+=c.ticks;
            c.group->cycle_calls+=c.calls;
            c.group->cycle_ticks+=c.ticks;
            ++c.group->cycle_retired;
        }
    }

    void append(Step step, uint64_t next, uint64_t times=1) {
        if (valid && expected!=step.pc) { ++discontinuities; reset(); }
        if (valid) {
            const auto last=previous(0).traits;
            if (step.traits&fallback) {
                if (last&fallback) ++adjacent;
                else if (!(last&helper)) ++to_checked;
            } else if ((last&fallback) && !(step.traits&helper)) ++to_native;
        }
        expected=next;
        ring[cursor++&mask]=step;
        valid=std::min(valid+1,2*depth);
        gap=std::min(gap+1,depth+1);
        if (next<=step.pc) close(next,times);
        // Compressed self-loops must not create a false longer candidate.
        if (times>1) valid=1;
    }

public:
    void owner_start() { cut_run(); }

    // A cut or rejected RET entered native code but did not retire the
    // complete leaf. Include the invocation without inventing an edge.
    void incomplete() {
        ++plain.excluded;
        ++linear.excluded;
        ++terminal.excluded;
        cut_run();
    }

    void boundary(bool external_service) {
        services+=external_service;
        reset();
    }

    void native(uint64_t pc, uint64_t next, unsigned traits, unsigned charges, uint64_t repeated=0,
                bool invoked=true) {
        if (valid && pc!=expected) { ++discontinuities; reset(); }
        if (!invoked) cut_run();
        else {
            const bool basic=!repeated && !(traits&(stack|transfer|split));
            const bool straight=basic && !(traits&branch);
            plain.add(straight && !(traits&(live|flags|unaligned)),traits,charges);
            linear.add(straight,traits,charges);
            terminal.add(basic,traits,charges);
            if (traits&branch) cut_run();
        }
        native_steps+=repeated+1;
        Step edge{pc,traits,charges};
        if (repeated) {
            // Only an emitted register self-loop can retire in bulk.
            append(edge,pc);
            if (repeated>1) append(edge,pc,repeated-1);
        }
        append(edge,next);
    }

    void scalar(uint64_t pc, uint64_t next) {
        cut_run();
        ++helpers;
        append({pc,helper,2},next);
    }

    void attempt(uint64_t pc, uint64_t next, uint64_t retired, uint64_t ticks,
                 CheckedProfile::Totals& form) {
        cut_run();
        ++attempts;
        if (pending.calls && pc!=retry_pc) reset();
        retry_pc=pc;
        ++pending.calls;
        pending.ticks+=ticks;
        if (!retired) { ++empty; return; }
        // A larger checked dispatch has no observable interior successors.
        if (retired!=1) { ++bulk; reset(); return; }
        ++checked_steps;
        pending.group=&form;
        costs[cursor&mask]=pending;
        pending={};
        append({pc,fallback,1},next);
    }

    void report(uint64_t frame, CheckedProfile::Scale ns, bool timed) const {
        plain.report(frame,"plain");
        linear.report(frame,"linear");
        terminal.report(frame,"terminal");
        std::fprintf(stderr,"ARM_COLD_CYCLES frame=%llu native=%llu checked=%llu attempts=%llu "
                     "zero=%llu bulk=%llu helpers=%llu external=%llu to_checked=%llu to_native=%llu "
                     "adjacent=%llu backward=%llu open=%llu unmatched=%llu overlap=%llu laps=%llu "
                     "events=%llu discontinuities=%llu timed=%u\n",frame,native_steps,checked_steps,
                     attempts,empty,bulk,helpers,services,to_checked,to_native,adjacent,backward,open,
                     unmatched,overlap,laps,events,discontinuities,unsigned(timed));
        constexpr const char* names[]{"existing","registers","lea","one_read","reads","stores",
            "vector","live_flags","condition","control","checked","service","split","no_flags"};
        static_assert(std::size(names)==count);
        for (unsigned i=0;i<count;++i) {
            const auto& t=groups[i];
            if (!t.laps) continue;
            std::fprintf(stderr,"ARM_COLD_CYCLE frame=%llu shape=%s runs=%llu laps=%llu hot=%llu "
                "one=%llu two=%llu three_four=%llu five_eight=%llu native=%llu charges=%llu "
                "checked=%llu checked_ns=%llu loads=%llu branches=%llu stores=%llu vector=%llu "
                "flags=%llu live=%llu other_cc=%llu transfer=%llu stack=%llu unaligned=%llu wide=%llu\n",
                frame,names[i],t.runs,t.laps,t.hot,t.one,t.two,t.three_four,t.laps-t.one-t.two-t.three_four,
                t.native,t.charges,t.calls,ns(t.ticks),t.loads,t.branches,t.stores,t.vectors,
                t.flags,t.live,t.other_cc,t.transfers,t.stack,t.unaligned,t.wide);
        }
    }
};
}
