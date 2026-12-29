#pragma once

#include "cold_forms.hpp"
#include "cold_trace.hpp"
#include <cstdio>
#include <map>
#include <unordered_map>

namespace ps5::cpu::cold {

// Only the C8 diagnostic observer creates a profile. Blocks retain a stable
// pointer into the bounded per-engine site table. All indexing, classification
// and storage growth occur on first use or a fresh executable generation.
class CheckedProfile {
public:
    enum Reason { semantics, prefix, memory, alignment, target, vector, capacity, unknown, count };
    struct Totals {
        uint64_t calls{}, retired{}, ticks{}, retries{}, invalidated{};
        uint64_t cycle_calls{}, cycle_retired{}, cycle_ticks{};
        void add(uint64_t n, uint64_t elapsed, bool retry, bool changed) {
            ++calls;
            retired+=n;
            ticks+=elapsed;
            retries+=retry;
            invalidated+=changed;
        }
    };
    using Group = std::array<Totals,count>;
    struct Site {
        uint64_t pc{}, epoch{};
        Group* group{};
        Totals total{};
        bool prefix{}, changed{};
    };
    using Scale = uint64_t (*)(uint64_t);
private:
    std::map<Form,Group> forms;
    std::unordered_map<uint64_t,Site> sites;
    Site other{0,0,&forms[Form{}]};
    Site* current{};
    Reason reason{unknown};
    bool retry{}, saw_frame{};
public:
    // Called only on a real compile, before recording the checked attempt.
    // A first visit is per session, even when the text epoch changes.
    enum Visit { initial, later, refill, unassigned, visits_count };
    Visit visit(uint64_t pc) const {
        if (!current || current==&other || current->pc!=pc) return unassigned;
        if (retry) return refill;
        return current->total.calls ? later : initial;
    }
    std::array<uint64_t,visits_count> visits() const {
        std::array<uint64_t,visits_count> result{};
        for (const auto& [_,site]:sites) {
            const auto& t=site.total;
            if (!t.calls) continue;
            ++result[initial];
            result[refill]+=t.retries;
            result[later]+=t.calls-1-t.retries;
        }
        result[unassigned]=other.total.calls;
        return result;
    }
    Site* decode(uint64_t pc, uint64_t epoch, std::span<const uint8_t> bytes) {
        if (sites.size()>=65536 && !sites.contains(pc)) return &other;
        auto& site=sites[pc];
        if (site.group && site.epoch==epoch) return &site;
        auto form=classify(bytes);
        site.pc=pc;
        site.changed=site.group!=nullptr;
        site.epoch=epoch;
        site.prefix=form.prefix;
        form.prefix=false; // The decline reason captures this separately.
        site.group=&forms[form];
        return &site;
    }
    void select(Site* site, Reason why) {
        current=site;
        reason=site && site->prefix && why==semantics?prefix:why;
        retry=false;
    }
    Totals& record(uint64_t pc, uint64_t retired, uint64_t ticks) {
        auto& site=current && current->pc==pc?*current:other;
        const auto kind=&site==&other && reason!=capacity?unknown:reason;
        site.total.add(retired,ticks,retry,site.changed);
        (*site.group)[kind].add(retired,ticks,retry,site.changed);
        site.changed=false;
        retry=!retired && current && current->pc==pc;
        if (retired) select(nullptr,unknown);
        return (*site.group)[kind];
    }
private:
    void report_groups(uint64_t frame, Scale ns, bool timed) const {
        static constexpr const char* names[]{"semantics","prefix","memory","alignment","target","vector","capacity","unknown"};
        static_assert(std::size(names)==count);
        // Independently sum the site ledger for reconciliation with the
        // owner, checked retirements and the grouped records below.
        Totals all=other.total;
        for (const auto& [_,site]:sites) {
            all.calls+=site.total.calls;
            all.retired+=site.total.retired;
            all.ticks+=site.total.ticks;
        }
        char label[48]="ARM_CHECKED_TERMINAL_FORM";
        if (frame) {
            std::fprintf(stderr,"ARM_CHECKED_TOTAL %llu %llu %llu %llu %d\n",
                         frame,all.calls,all.retired,ns(all.ticks),timed);
            std::snprintf(label,sizeof(label),"ARM_CHECKED_FORM %llu",frame);
        } else {
            if (!all.calls) return;
            std::fprintf(stderr,"ARM_CHECKED_TERMINAL_TOTAL %llu %llu %llu\n",
                         all.calls,all.retired,ns(all.ticks));
        }
        for (const auto& [form,group]:forms) for (unsigned i=0;i<count;++i) {
            const auto& r=group[i];
            if (!r.calls) continue;
            std::fprintf(stderr,"%s %s %u %s %s %llu %llu %llu %llu %llu\n",
                         label,form.family.data(),form.bits,form.address.data(),names[i],
                         r.calls,r.retired,ns(r.ticks),r.retries,r.invalidated);
            if (frame && r.cycle_calls)
                std::fprintf(stderr,"ARM_CHECKED_CYCLE_FORM %llu %s %u %s %s %llu %llu %llu\n",
                             frame,form.family.data(),form.bits,form.address.data(),names[i],
                             r.cycle_calls,r.cycle_retired,ns(r.cycle_ticks));
        }
    }
public:
    void snapshot(uint64_t frame, Scale ns, bool timed) {
        if (!frame) return;
        saw_frame=true;
        if (frame==1 || frame==1821 || frame==1940) report_groups(frame,ns,timed);
    }
    void report_sites(Scale ns) const {
        // Only teardown before the first frame needs a substitute ledger.
        if (!saw_frame) report_groups(0,ns,false);
        auto emit=[&](const Site& site) {
            const auto& t=site.total;
            if (t.calls && observer) std::fprintf(stderr,"ARM_CHECKED_SITE %llu %llu %llu %llu\n",
                observer->site_id(site.pc),t.calls,t.retired,ns(t.ticks));
        };
        for (const auto& [_,site]:sites) emit(site);
        emit(other);
    }
};
}
