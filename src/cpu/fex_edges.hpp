#pragma once
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

namespace ps5::cpu {
// Profiles only rank edges. FEX revalidates both endpoints during decode.
class FexEdges {
    struct Branch {
        uint64_t taken, next;
        uint64_t counts[2]{};
        uint64_t snapshot[2]{};
    };
    static constexpr size_t limit = 65536;
    std::unordered_map<uint64_t, Branch> samples;
    std::unordered_map<uint64_t, uint64_t> hot;
    static bool enabled(const char* name) {
        auto value = std::getenv(name);
        return value && std::string_view(value) == "1";
    }
    const bool train = enabled("PS5_FEX_TRAIN_EDGES");
    const bool verbose = enabled("PS5_FEX_HOT_VERBOSE");

    static uint64_t boundary(const char* name) {
        auto value = std::getenv(name);
        if (!value || !*value) return UINT64_MAX;
        uint64_t out{};
        auto end = value + std::string_view(value).size();
        auto [p, ec] = std::from_chars(value, end, out);
        return ec == std::errc{} && p == end ? out : UINT64_MAX;
    }
    const uint64_t start = boundary("PS5_FEX_LOOP_AFTER"), end_frame = boundary("PS5_FEX_LOOP_THROUGH");
    const bool whole = enabled("PS5_FEX_LOOP_TOTAL");
    bool started{}, finished{}, incomplete{};
    uint64_t last{};

    void parse(std::string_view text) {
        for (size_t rows = 0; !text.empty(); ++rows) {
            auto end = text.find('\n');
            auto line = text.substr(0, end);
            text.remove_prefix(end == text.npos ? text.size() : end + 1);
            uint64_t values[4]{};
            for (unsigned i = 0; i < 4; ++i) {
                auto last = line.data() + line.size();
                auto [p, ec] = std::from_chars(line.data(), last, values[i], i < 2 ? 16 : 10);
                if (rows >= limit || ec != std::errc{} ||
                    (i < 3 ? p == last || *p != ' ' : p != last)) {
                    hot.clear();
                    return;
                }
                if (i < 3) line.remove_prefix(p - line.data() + 1);
            }
            auto [pc, dst, hits, total] = values;
            if (hits > total || !total) {
                hot.clear();
                return;
            }
            if (hits >= 32 && hits >= total - total / 10 && dst > pc && (dst >> 12) == (pc >> 12)) {
                auto [it, inserted] = hot.emplace(pc, dst);
                if (!inserted && it->second != dst) it->second = 0;
            }
        }
    }
public:
    FexEdges() {
        auto path = std::getenv("PS5_FEX_HOT_REGIONS");
        if (train || !path || !*path) return;
        int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return;
        struct stat st{};
        std::string data;
        if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= 6 * 1024 * 1024) {
            data.resize(st.st_size);
            if (read(fd, data.data(), data.size()) != st.st_size) data.clear();
        }
        close(fd);
        parse(data);
    }
    uint64_t successor(uint64_t pc, uint64_t taken, uint64_t next) const {
        auto it = hot.find(pc);
        if (it == hot.end() || !it->second || (it->second != taken && it->second != next)) return 0;
        if (verbose) std::fprintf(stderr, "FEX_HOT_REGION from=%llx to=%llx\n", pc, it->second);
        return it->second;
    }
    uint64_t* counters(uint64_t pc, uint64_t taken, uint64_t next) {
        if (!train) return nullptr;
        if (samples.size() >= limit && !samples.contains(pc)) {
            if (!finished) incomplete = true;
            return nullptr;
        }
        // Node addresses survive rehash. Never recycle a slot for changed text.
        auto& b = samples.try_emplace(pc, Branch{taken, next}).first->second;
        if (b.taken == taken && b.next == next) return b.counts;
        if (!finished) incomplete = true;
        return nullptr;
    }
    void invalidate() {
        // An identical branch can now refer to a different loop body.
        if ((whole && !samples.empty()) || (started && !finished)) incomplete = true;
    }
    void frame(uint64_t seq) {
        if (!train || whole || start >= end_frame || end_frame == UINT64_MAX || finished) return;
        if (started && seq != last + 1) incomplete = true;
        last = seq;
        // Counter addresses are embedded in generated code. Copy values
        // only while execution is paused. New nodes have zero baselines.
        if (seq == start && !started) {
            started = true;
            for (auto& [pc, b] : samples)
                for (unsigned i : {0, 1}) b.snapshot[i] = b.counts[i];
        } else if (seq == end_frame && started) {
            finished = true;
            for (auto& [pc, b] : samples)
                for (unsigned i : {0, 1}) {
                    if (b.counts[i] < b.snapshot[i]) incomplete = true;
                    b.snapshot[i] = b.counts[i] - b.snapshot[i];
                }
        }
    }
    ~FexEdges() {
        if (train && (whole || (start < end_frame && end_frame != UINT64_MAX))) {
            const bool valid = (whole || finished) && !incomplete;
            size_t rows = 0;
            if (valid) {
                for (const auto& [pc, b] : samples) {
                    auto counts = whole ? b.counts : b.snapshot;
                    if (!counts[0] && !counts[1]) continue;
                    std::fprintf(stderr, "FEX_ARMS %llx %llx %llx %llu %llu\n",
                                 pc, b.taken, b.next, counts[0], counts[1]);
                    ++rows;
                }
            }
            const char* status = valid ? "complete" : "incomplete";
            if (whole) std::fprintf(stderr, "FEX_LOOP_TOTAL %zu %s\n", rows, status);
            else std::fprintf(stderr, "FEX_WINDOW %llu %llu %zu %s\n", start, end_frame, rows, status);
        }
        for (const auto& [pc, b] : samples) {
            auto total = b.counts[0] + b.counts[1];
            if (!total) continue;
            bool fall = b.counts[1] > b.counts[0];
            std::fprintf(stderr, "FEX_EDGE %llx %llx %llu %llu\n", pc, fall ? b.next : b.taken,
                         b.next == b.taken ? total : b.counts[fall], total);
        }
    }
};
}
