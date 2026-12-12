#include "ps5/cpu.hpp"
#include "serialized.inc"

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
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Word = uint32_t;
namespace {
constexpr uint64_t code = 0x400000, data = 0x600000, stack = 0x800000, tls = 0x900000;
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

void benchmark(bool full) {
    auto cpu = machine(page + 1048576);
    std::array<Word, 10> state{0, 0, 1, 2, 3, 4};
    write(*cpu, data, state);
    std::vector<uint8_t> source(524288), destination(source.size());
    for (size_t i = 0; i < source.size(); ++i) source[i] = i * 31 + 17;
    cpu->write(data + page, source);
    Word expected = 0x51a7;
    for (unsigned i = 0; i < 100000; ++i) {
        expected = expected * 1664525u + 1013904223u;
        if (expected & 0x8000) expected += 17;
    }
    write(*cpu, tls, data);
    auto thread = cpu->create({tick, stack + page, tls});
    auto sample = [&](Word operation) {
        write(*cpu, tls + 8, operation);
        auto start = Clock::now();
        auto limit = start + 1s;
        unsigned calls = 0;
        for (;;) {
            auto result = cpu->run(thread, 16384, limit);
            if (result.reason == Reason::budget) continue;
            require(result.reason == Reason::service, "tick_exit");
            if (result.state.rsp == stack + page) {
                require(calls == 64 && result.state.rax == 64, "service_return");
                break;
            }
            require(calls < 64 && result.state.rdi == calls, "service_order");
            cpu->set_r11(thread, ++calls);
        }
        double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        if (operation == 0) {
            read(*cpu, data, state);
            require(state[0] == 8 && state[1] == expected, "alignment_or_scalar");
            for (unsigned i = 0; i < 4; ++i)
                require(state[6 + i] == 16384 * (1 + i), "paddd");
            cpu->read(data + page + source.size(), destination);
            require(destination == source, "memory_copy");
            ++source[0];
            write(*cpu, data + page, source[0]);
        }
        return ms;
    };
    sample(6);
    sample(0);
    if (!full) return;
    double services = 0;
    for (int i = 0; i < 100; ++i) services += sample(6);
    for (int i = 0; i < 100; ++i) sample(0);
    printf("{\"service_batch_us\":%.3f,\"batches\":[", services * 10);
    for (int batch = 0; batch < 3; ++batch) {
        std::array<double, 1000> times;
        for (auto& ms : times) ms = sample(0);
        std::sort(times.begin(), times.end());
        printf("%s{\"p50_ms\":%.6f,\"p95_ms\":%.6f}", batch ? "," : "", times[499], times[949]);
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
    if (mode == "bench" || mode == "smoke") benchmark(mode == "bench");
    else {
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
