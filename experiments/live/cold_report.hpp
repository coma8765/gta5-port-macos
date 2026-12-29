#pragma once
#include "cpu/cold_trace.hpp"
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace ps5::runtime {
class ColdReport final : public cpu::cold::Trace {
    struct Span { const char* stage; uint64_t start, end; };
    struct Gap { uint64_t count{}, ns{}; };
    std::mutex lock;
    std::vector<Span> spans;
    std::map<std::pair<uint64_t, std::string>, Gap> gaps;
    std::map<uint64_t,uint64_t> ordinals;
    uint64_t selected{}, dropped{};
    static bool equals(const char* key, std::string_view value) {
        const auto* p = std::getenv(key);
        return p && value == p;
    }
public:
    ColdReport() {
        if (!equals("PS5_EXPERIMENT_ARM_COLD", "1") || !equals("PS5_ARM_COLD_CASE", "cold")) return;
        cpu::cold::observer = this;
        selected = cpu::cold::trace_now();
    }
    void interval(const char* stage, uint64_t begin, uint64_t end) override {
        std::lock_guard guard(lock);
        if (spans.size() < 1048576) spans.push_back({stage, begin, end});
        else ++dropped;
    }
    void miss(uint64_t pc, const char* reason, uint64_t ns) override {
        std::lock_guard guard(lock);
        auto key = std::make_pair(pc, std::string(reason));
        if (gaps.size() >= 65536 && !gaps.contains(key)) { ++dropped; return; }
        auto& gap = gaps[key];
        ++gap.count;
        gap.ns += ns;
    }
    uint64_t site_id(uint64_t pc) override {
        if (!pc) return 0;
        std::lock_guard guard(lock);
        if (ordinals.size()>=131072 && !ordinals.contains(pc)) return 0;
        return ordinals.try_emplace(pc,ordinals.size()+1).first->second;
    }
    ~ColdReport() override {
        if (!selected) return;
        const auto drained = cpu::cold::trace_now();
        cpu::cold::observer = nullptr;
        std::fprintf(stderr, "ARM_COLD_SESSION %llu %llu %llu %llu\n",
                     selected, first_guest.load(), drained, dropped);
        for (const auto& s : spans)
            std::fprintf(stderr, "ARM_COLD_SPAN %s %llu %llu\n", s.stage, s.start, s.end);
        for (const auto& [key, gap] : gaps)
            std::fprintf(stderr, "ARM_COLD_GAP %llu %s %llu %llu\n",
                         site_id(key.first), key.second.c_str(), gap.count, gap.ns);
    }
};
}
