// Standalone synthetic diagnostic. No guest inputs or engine execution.
#include "arm_native.hpp"
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <time.h>

namespace {
using ps5::cpu::FexMemory;
using ps5::cpu::arm_native::WindowCache;
constexpr unsigned page = 4096, width = sizeof(uint64_t);
struct Op {
    uint64_t address;
    uint8_t* expected;
    uint64_t store{}; // zero selects a read
};
using Trace = std::array<Op, 4>;

void check(bool ok) {
    if (!ok) throw std::runtime_error("mapping probe mismatch");
}
uint8_t* resolve(WindowCache& cache, FexMemory& memory, Op op) {
    auto& window = cache.select(op.address);
    return op.store ? window.access<true>(memory, op.address, width)
                    : window.access<false>(memory, op.address, width);
}

struct Counts {
    uint64_t reads{}, writes{}, denied{}, sum{};
    bool operator==(const Counts&) const = default;
};
template<bool Lookup, bool Payload>
[[gnu::noinline]] Counts replay(WindowCache& cache, FexMemory& memory,
                                const Trace& trace, unsigned repeats) {
    Counts result;
    for (unsigned i = 0; i < repeats; ++i) {
        for (auto op : trace) {
            // Keep trace traffic common and synthetic stores observable.
            asm volatile("" : : "r"(op.address), "r"(op.expected), "r"(op.store) : "memory");
            auto* p = Lookup ? resolve(cache, memory, op) : op.expected;
            asm volatile("" : : "r"(p));
            if (!p) {
                ++result.denied;
            } else if (op.store) {
                ++result.writes;
                if constexpr (Payload) std::memcpy(p, &op.store, width);
            } else {
                ++result.reads;
                if constexpr (Payload) {
                    uint64_t value;
                    std::memcpy(&value, p, width);
                    result.sum += value;
                }
            }
        }
    }
    return result;
}

uint64_t cpu_ns() {
    timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts)) throw std::runtime_error("thread clock failed");
    return uint64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

void run(bool measure) {
    FexMemory memory;
    WindowCache cache;
    constexpr unsigned stride = 128 * page;
    auto* data = memory.map(0, 2 * page, 6);
    auto* other = memory.map(stride, page, 6);
    memory.map(2 * stride, page, 5);
    auto verify = [&](const Trace& trace) {
        for (auto op : trace) check(resolve(cache, memory, op) == op.expected);
    };
    auto exercise = [&](const char* name, Trace trace) {
        verify(trace);
        auto reset = [&] {
            std::memset(data, 1, 2 * page);
            std::memset(other, 2, page);
        };
        auto snapshot = [&] {
            std::array<uint8_t, 3 * page> bytes;
            std::memcpy(bytes.data(), data, 2 * page);
            std::memcpy(bytes.data() + 2 * page, other, page);
            return bytes;
        };
        const unsigned repeats = measure ? 262144 : 2;
        reset();
        const auto initial = snapshot();
        const auto reference = replay<false, true>(cache, memory, trace, repeats);
        const auto final = snapshot();
        struct Mode {
            const char* label;
            decltype(&replay<false, false>) execute;
            bool payload;
        };
        constexpr Mode modes[] = {
            {"control", replay<false, false>, false}, {"lookup", replay<true, false>, false},
            {"full", replay<true, true>, true}, {"payload", replay<false, true>, true}
        };
        for (unsigned round = 0; round < (measure ? 16u : 1u); ++round) {
            for (unsigned j = 0; j < 4; ++j) {
                const auto& mode = modes[(round / 2 + (round % 2 ? 3 - j : j)) % 4];
                verify(trace);
                reset();
                const auto start = measure ? cpu_ns() : 0;
                const auto result = mode.execute(cache, memory, trace, repeats);
                const auto end = measure ? cpu_ns() : 0;
                auto expected = reference;
                if (!mode.payload) expected.sum = 0;
                check(result == expected && snapshot() == (mode.payload ? final : initial));
                if (measure) {
                    check(end > start);
                    std::printf("%s,%u,%s,%llu,%llu,%llu,%llu\n", name, round, mode.label,
                                (unsigned long long)result.reads, (unsigned long long)result.writes,
                                (unsigned long long)result.denied, (unsigned long long)(end - start));
                }
            }
        }
    };

    const Op read{0, data}, write{0, data, 17}, alias{stride, other};
    const Op cross{page - 4, data + page - 4}, store{page - 4, data + page - 4, 31};
    exercise("hot", {read, {8, data + 8}, {16, data + 16}, {24, data + 24}});
    exercise("mixed", {read, write, read, {0, data, 23}});
    exercise("collision", {read, alias, read, alias});
    exercise("cross", {cross, store, cross, store});
    memory.protect(page, page, 4);
    exercise("rights", {Op{page - 4, nullptr, 31}, cross, {page, data + page}, {page, nullptr, 1}});
    memory.protect(page, page, 6);
    verify({store, cross, write, read});
    const ps5::cpu::GpuWriteRange fence{page + 1, 1};
    memory.fence_gpu_pages({&fence, 1});
    exercise("fenced", {Op{page - 4, nullptr}, read, {page, nullptr, 1}, write});
    memory.release_gpu_pages();
    verify({cross, store, read, write});
    exercise("denied", {Op{2 * stride, nullptr}, {2 * stride, nullptr, 1},
                        {2 * page - 4, nullptr}, {UINT64_MAX, nullptr}});
}
}

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const std::string_view option(argv[1]);
    if (option == "--check") {
        run(false);
        std::puts("7 synthetic traces passed, timing disabled");
    } else if (option == "--measure") {
        std::puts("trace,round,mode,allowed_reads,allowed_writes,denied,thread_ns");
        run(true);
    } else return 2;
}
