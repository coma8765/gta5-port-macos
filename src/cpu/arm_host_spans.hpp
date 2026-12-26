#pragma once

#include <cinttypes>
#include <cstdio>

namespace ps5::cpu {
// The single engine owner records calls, never guest addresses or payloads.
// No clocks, counters or output on the normal application path.
struct HostSpanStats {
#ifdef PS5_ARM_HOST_SPAN_STATS
    uint64_t probes[2]{}, hits[2]{};
    uint64_t attempts{}, writes{}, bytes{}, gpu_denied{};

    void probe(bool gpu) { ++probes[gpu]; }
    void hit(bool gpu) { ++hits[gpu]; }
    void denied() { ++gpu_denied; }
    void attempt() { ++attempts; }
    void direct(uint64_t size) { ++writes; bytes += size; }
    uint64_t count() const { return hits[0] + hits[1]; }

    void flush(uint64_t frame, unsigned mode) {
        std::fprintf(stderr,
            "ARM_HOST_SPANS frame=%" PRIu64 " enabled=%u cpu=%" PRIu64 " cpu_hits=%" PRIu64
            " gpu=%" PRIu64 " gpu_hits=%" PRIu64 " writes=%" PRIu64
            " direct=%" PRIu64 " bytes=%" PRIu64 " gpu_denied=%" PRIu64 "\n",
            frame, mode, probes[0], hits[0], probes[1], hits[1], attempts, writes, bytes, gpu_denied);
        *this = {};
    }
#else
    void probe(bool) {}
    void denied() {}
    void attempt() {}
#ifdef PS5_ARM_NATIVE_READ_STATS
    uint64_t total{}, writes{};
    void direct(uint64_t) { ++writes; }
    void hit(bool) { ++total; }
    uint64_t count() const { return total; }
#else
    void hit(bool) {}
    void direct(uint64_t) {}
#endif
#endif
};
}
