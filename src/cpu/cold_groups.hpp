#pragma once

#include <array>
#include <cstdint>
#include <cstdio>

namespace ps5::cpu::cold {

// Facts about a completed access only. No host address or permission to
// access memory is retained. An extent never crosses an owner boundary.
struct ObservedRange {
    uint64_t base{}, bytes{};
    bool writable{};
    bool contains(uint64_t address, unsigned width) const {
        return width && bytes>=width && address-base<=bytes-width;
    }
};
struct GroupOperand {
    ObservedRange range{};
    uint64_t address{};
    unsigned width{};
    uint16_t inputs{}, outputs{};
    bool copy{};
};

// Full observer only. Each policy greedily partitions the same stream,
// independently. Credits for different policies must never be summed.
class GroupProfile {
    enum Mode { all, single, independent };
    enum Mix { registers, one, shared, distinct, kinds };
    enum Op { scalar_read, scalar_write, scalar_reg, vector_read, vector_write, vector_reg, ops };
    struct Shape {
        uint64_t groups{}, removable{}, scalar{}, vector{}, mixed{}, mixed_ram{},
                 read_write{}, with_reg{}, alias{}, flags{}, live{}, unaligned{}, dependent{};
    } shapes[kinds]{};
    struct Segment {
        unsigned length{}, charges{}, accesses{};
        uint16_t modified{};
        uint8_t operations[ops]{};
        ObservedRange first{};
        bool distinct{}, alias{}, flags{}, live{}, unaligned{}, dependent{};
    };
    struct Span { uint64_t address{}; unsigned width{}; bool store{}; };
    std::array<Span,8> spans{};
    struct Policy {
        Segment run{};
        uint64_t bins[9]{}, excluded{}, missing{}, state{}, capacity{}, extent{}, rights{}, dependency{},
                 removable{}, charges{}, operations[ops]{};

        void report(uint64_t frame, const char* kind) const {
            std::fprintf(stderr,"ARM_COLD_GROUP frame=%llu kind=%s excluded=%llu missing=%llu state=%llu "
                "cap=%llu extent=%llu rights=%llu dependency=%llu one=%llu two=%llu three=%llu "
                "four=%llu five=%llu six=%llu seven=%llu eight=%llu removable=%llu charges=%llu "
                "scalar_load=%llu scalar_store=%llu scalar_reg=%llu vector_load=%llu vector_store=%llu vector_reg=%llu\n",
                frame,kind,excluded,missing,state,capacity,extent,rights,dependency,bins[1],bins[2],
                bins[3],bins[4],bins[5],bins[6],bins[7],bins[8],removable,charges,
                operations[scalar_read],operations[scalar_write],operations[scalar_reg],
                operations[vector_read],operations[vector_write],operations[vector_reg]);
        }
    } policies[3]{};

    void classify(const Segment& s) {
        const auto& op=s.operations;
        const bool a=op[scalar_read] || op[scalar_write], b=op[vector_read] || op[vector_write];
        const bool scalar=a || op[scalar_reg], vector=b || op[vector_reg];
        auto& t=shapes[!s.accesses?registers:s.accesses==1?one:s.distinct?distinct:shared];
        ++t.groups;
        t.removable+=s.length-1;
        t.scalar+=!vector;
        t.vector+=!scalar;
        t.mixed+=scalar && vector;
        t.mixed_ram+=a && b;
        t.read_write+=(op[scalar_read] || op[vector_read]) && (op[scalar_write] || op[vector_write]);
        t.with_reg+=op[scalar_reg] || op[vector_reg];
        t.alias+=s.alias;
        t.flags+=s.flags;
        t.live+=s.live;
        t.unaligned+=s.unaligned;
        t.dependent+=s.dependent;
    }

    void finish(Mode mode) {
        auto& p=policies[mode];
        auto& s=p.run;
        if (!s.length) return;
        ++p.bins[s.length];
        if (s.length>1) {
            p.removable+=s.length-1;
            p.charges+=s.charges;
            for (unsigned i=0;i<ops;++i) p.operations[i]+=s.operations[i];
            if (mode==all) classify(s);
        }
        s={};
    }

public:
    void cut(bool excluded=false) {
        for (auto m:{all,single,independent}) {
            finish(m);
            policies[m].excluded+=excluded;
        }
    }

    [[gnu::noinline]] void add(const GroupOperand& o, unsigned charges, unsigned limit, bool vector,
                               bool store, bool flags, bool live, bool unaligned) {
        if (o.width && (!o.range.contains(o.address,o.width) || (store && !o.range.writable))) {
            for (auto& p:policies) ++p.missing;
            return cut(true);
        }
        for (auto m:{all,single,independent}) {
            auto& p=policies[m];
            auto& s=p.run;
            if (m==independent && (live || o.copy)) {
                ++p.state;
                ++p.excluded;
                finish(m);
                continue;
            }
            if (s.length==8 || s.charges+charges>limit) { ++p.capacity; finish(m); }
            if (m==independent && (s.modified&o.inputs)) { ++p.dependency; finish(m); }
            if (o.width && s.accesses) {
                const bool covered=s.first.contains(o.address,o.width);
                if (!covered || (store && !s.first.writable)) {
                    if (m==all) s.distinct=true;
                    else {
                        if (covered) ++p.rights;
                        else ++p.extent;
                        finish(m);
                    }
                }
            }
            if (o.width) {
                if (!s.accesses) s.first=o.range;
                if (m==all) {
                    // Only the order of touched byte ranges is examined.
                    for (unsigned i=0;i<s.accesses && !s.alias;++i) {
                        const auto& prior=spans[i];
                        s.alias=(store || prior.store) && o.address<prior.address+prior.width &&
                                prior.address<o.address+o.width;
                    }
                    spans[s.accesses]={o.address,o.width,store};
                }
                ++s.accesses;
            }
            ++s.length;
            s.charges+=charges;
            s.dependent|=(s.modified&o.inputs)!=0;
            s.modified|=o.outputs;
            s.flags|=flags;
            s.live|=live;
            s.unaligned|=unaligned;
            ++s.operations[vector ? (!o.width?vector_reg:store?vector_write:vector_read) :
                                    (!o.width?scalar_reg:store?scalar_write:scalar_read)];
        }
    }

    void report(uint64_t frame) {
        cut();
        policies[all].report(frame,"all");
        policies[single].report(frame,"single");
        policies[independent].report(frame,"independent");
        constexpr const char* names[]{"registers","one","shared","distinct"};
        static_assert(std::size(names)==kinds);
        for (unsigned i=0;i<kinds;++i) {
            const auto& t=shapes[i];
            std::fprintf(stderr,"ARM_COLD_GROUP_MIX frame=%llu kind=%s groups=%llu removable=%llu "
                "scalar=%llu vector=%llu mixed=%llu mixed_ram=%llu read_write=%llu with_reg=%llu "
                "alias=%llu flags=%llu live=%llu unaligned=%llu dependent=%llu\n",
                frame,names[i],t.groups,t.removable,t.scalar,t.vector,t.mixed,t.mixed_ram,t.read_write,
                t.with_reg,t.alias,t.flags,t.live,t.unaligned,t.dependent);
        }
    }
};
}
