#include "../../src/cpu/reference.hpp"
#include "runtime/session.hpp"
#include "ps5/cpu.hpp"
#include "serialized.inc"
#include <unicorn/unicorn.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <random>
#include <stdexcept>
#include <string_view>
#include <vector>
#include <sys/resource.h>
#include <unistd.h>

using namespace ps5::cpu;
using namespace ps5::runtime;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Word = uint32_t;
namespace {
constexpr uint64_t code = 0x400000, data = 0x600000, stack = 0x880000, tls = 0x900000;
constexpr uint64_t page = 4096;
constexpr uint64_t tick = code + 128;

void require(bool pass, const char* error) {
    if (!pass) throw std::runtime_error(error);
}

template<class T> void write(Engine& cpu, uint64_t at, const T& value) {
    cpu.write(at, {reinterpret_cast<const uint8_t*>(&value), sizeof(T)});
}

template<class T> void read(Engine& cpu, uint64_t at, T& value) {
    cpu.read(at, {reinterpret_cast<uint8_t*>(&value), sizeof(T)});
}

auto machine(uint64_t size) {
    auto cpu = unicorn();
    cpu->map(code, page, 5);
    cpu->write(code, serialized_bin);
    cpu->map(data, size, 6);
    cpu->map(stack, 2 * page, 6);
    cpu->map(tls, 2 * page, 6);
    return cpu;
}

// This is a deterministic scheduling stress harness. The engine has no
// knowledge of the runnable set, switching policy or guest service ABI.
void schedule(unsigned seed) {
    auto cpu = machine(page);
    std::mt19937 random(seed);
    unsigned thread[2];
    for (unsigned i : {0u, 1u}) {
        write(*cpu, tls + i * page, Word(101 + i));
        thread[i] = cpu->create({.rip = code, .rsp = stack + (i + 1) * page,
                                 .fs = tls + i * page, .rdi = data});
    }
    std::array<bool, 2> done{};
    std::array<unsigned, 2> slices{};
    auto limit = Clock::now() + 5s;
    unsigned i = random() & 1;
    while (!done[0] || !done[1]) {
        if (!done[i]) {
            ++slices[i];
            auto result = cpu->run(thread[i], 256 + random() % 4096, limit);
            require(result.state.fs == tls + i * page, "tls_base");
            if (result.reason == Reason::service) {
                require(result.trap_pc == code + 77 && result.state.rip == code + 78, "schedule_trap");
                require(result.state.rax == 101 + i && result.state.rsp == stack + (i + 1) * page,
                        "tls_or_stack");
                done[i] = true;
            } else {
                require(result.reason == Reason::budget, "expected_schedule_yield");
            }
        }
        i ^= 1;
    }
    std::array<Word, 4> record;
    read(*cpu, data, record);
    require(record[0] == 200000, "lock_increment");
    require(record[1] == 12345 && record[2] == 1 && record[3] == 12345, "message_order");
    require(slices[0] > 1 && slices[1] > 1, "missing_switches");
}

void benchmark(bool full, unsigned contexts) {
    // Split one fixed Step 1 workload. Each context has its own TLS, stack,
    // input, output and service sequence in the same guest address space.
    constexpr uint64_t stride = page + 1048576;
    const unsigned bytes = 524288 / contexts;
    const unsigned calls = 64 / contexts;
    const unsigned vectors = 16384 / contexts;
    auto cpu = machine(stride * contexts);
    std::array<Word, 10> state{0, 0, 1, 2, 3, 4};
    std::vector<uint8_t> source(524288), destination(source.size());
    for (size_t i = 0; i < source.size(); ++i) source[i] = i * 31 + 17 + i / bytes;
    std::array<unsigned, 2> thread{};
    std::array<Word, 2> expected{};
    Word seed = 0x51a7;
    for (unsigned i = 0; i < contexts; ++i) {
        const uint64_t base = data + i * stride;
        const uint64_t fs = tls + i * page;
        write(*cpu, base, state);
        cpu->write(base + page, std::span(source).subspan(i * bytes, bytes));
        write(*cpu, fs, base);
        // Offset 8 is the operation. The next fields parameterize tick.S.
        write(*cpu, fs + 12, std::array<Word, 5>{seed, 100000 / contexts, vectors,
                                                  Word(page + bytes), calls});
        thread[i] = cpu->create({tick, stack + (i + 1) * page, fs});
        for (unsigned j = 0; j < 100000 / contexts; ++j) {
            seed = seed * 1664525u + 1013904223u;
            if (seed & 0x8000) seed += 17;
        }
        expected[i] = seed;
    }
    unsigned switches = 0;
    auto sample = [&](Word operation) {
        for (unsigned i = 0; i < contexts; ++i) write(*cpu, tls + i * page + 8, operation);
        auto start = Clock::now();
        auto limit = start + 1s;
        std::array<unsigned, 2> observed{};
        // serialized.S has separate INT3 sites for the callback and tick completion.
        constexpr Trap finish{tick + 29, tick + 30}, callback{tick + 32, tick + 33};
        constexpr Trap allowed[]{finish, callback};
        Session session(*cpu, std::span(thread).first(contexts), 16384, 1024, limit);
        unsigned active = contexts;
        while (active) {
            auto [id, result] = session.dispatch(allowed);
            require(result.reason == Reason::service, "tick_exit");
            const unsigned i = id == thread[0] ? 0 : 1;
            if (result.trap_pc == finish.pc) {
                require(result.state.rsp == stack + (i + 1) * page, "tick_stack");
                require(observed[i] == calls && result.state.rax == calls, "service_return");
                session.retire(id);
                --active;
            } else {
                require(observed[i] < calls && result.state.rdi == observed[i], "service_order");
                cpu->set_r11(id, ++observed[i]);
            }
        }
        switches = session.switches();
        double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        require(contexts == 1 ? switches == 0 : switches >= 2, "switch_count");
        if (operation == 0) {
            for (unsigned i = 0; i < contexts; ++i) {
                const uint64_t base = data + i * stride;
                read(*cpu, base, state);
                require(state[0] == 8 && state[1] == expected[i], "alignment_or_scalar");
                for (unsigned lane = 0; lane < 4; ++lane)
                    require(state[6 + lane] == vectors * (1 + lane), "paddd");
                cpu->read(base + page + 524288, std::span(destination).subspan(i * bytes, bytes));
            }
            require(destination == source, "memory_copy");
            for (unsigned i = 0; i < contexts; ++i) {
                ++source[i * bytes];
                write(*cpu, data + i * stride + page, source[i * bytes]);
            }
        }
        return ms;
    };
    sample(6);
    sample(0);
    if (!full) return;
    double services = 0;
    for (int i = 0; i < 100; ++i) services += sample(6);
    for (int i = 0; i < 100; ++i) sample(0);
    printf("{\"mode\":\"%s\",\"contexts\":%u,\"service_batch_us\":%.3f,\"batches\":[",
           contexts == 1 ? "single" : "serialized_pair", contexts, services * 10);
    for (int batch = 0; batch < 3; ++batch) {
        std::array<double, 1000> times;
        unsigned total = 0;
        for (auto& ms : times) {
            ms = sample(0);
            total += switches;
        }
        std::sort(times.begin(), times.end());
        printf("%s{\"p50_ms\":%.6f,\"p95_ms\":%.6f,\"switches\":%u}", batch ? "," : "",
               times[499], times[949], total);
    }
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    printf("],\"peak_bytes\":%ld,\"pagesize\":%d,\"compiler\":\"%s\"}\n",
           usage.ru_maxrss, getpagesize(), __clang_version__);
}
}

int main(int argc, char** argv) try {
    if (argc != 2) return 2;
    std::string_view mode(argv[1]);
    if (mode == "configuration") {
        const auto version = uc_version(nullptr, nullptr);
        printf(R"({"version":"%u.%u.%u","build":"%s","compiler":"%s","page_size":%d})" "\n",
               version >> 24, (version >> 16) & 255, (version >> 8) & 255,
               PS5_CONFIGURATION, __clang_version__, getpagesize());
    } else if (mode == "bench") benchmark(true, 1);
    else if (mode == "bench-pair") benchmark(true, 2);
    else if (mode == "smoke") {
        benchmark(false, 1);
        benchmark(false, 2);
    } else {
        unsigned seed;
        auto end = mode.data() + mode.size();
        auto [ptr, ec] = std::from_chars(mode.data(), end, seed);
        if (ec != std::errc{} || ptr != end) return 2;
        schedule(seed);
    }
} catch (const std::runtime_error& error) {
    fprintf(stderr, "%s\n", error.what());
    return std::string_view(error.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
