#include "cpu/uma_reads.hpp"

#include <array>
#include <chrono>
#include <memory>
#include <string>

using namespace ps5::cpu;

namespace {
using Clock = std::chrono::steady_clock;
constexpr uint64_t page = 16384, code = 0x400000, data = 0x100000;

void instruction_reads(bool fex) {
    std::unique_ptr<std::FILE, decltype(&std::fclose)> log(std::tmpfile(), std::fclose);
    if (!log) throw std::runtime_error("missing watch log");
    auto cpu = fex ? fexcore() : unicorn();
    cpu->map(code, page, 5);
    cpu->map(data, page, 6);
    cpu->protect_data(data, page, 6);
    // Read four bytes, replace byte one, then load all four again.
    cpu->write(code, std::array<uint8_t, 9>{
        0x8b, 0x07, 0xc6, 0x47, 0x01, 0x05, 0x8b, 0x07, 0xcc});
    const auto thread = cpu->create({.rip = code, .rdi = data});
    constexpr std::array ranges{GpuWriteRange{data, 4}};
    unsigned joins = 0;
    if (!cpu->defer_gpu_writes(ranges, [&] {
        ++joins;
        cpu->write(data, std::array<uint8_t, 4>{1,2,3,4});
        watch_uma_outputs(*cpu, 7, ranges, log.get());
    })) throw std::runtime_error("missing delayed publication");
    const auto result = cpu->run(thread, 12, Clock::now() + std::chrono::seconds(2));
    cpu->finish_gpu_writes();
    if (joins != 1 || result.reason != Reason::service || result.state.rax != 0x04030501)
        throw std::runtime_error("observed program changed");
    std::array<uint8_t, 4> host{};
    cpu->read(data, host);
    cpu->unmap_data(data, page);
    cpu->map(data, page, 6);
    const auto next = cpu->create({.rip = code, .rdi = data});
    if (cpu->run(next, 12, Clock::now() + std::chrono::seconds(2)).state.rax != 0x500)
        throw std::runtime_error("remapped data changed");
    std::rewind(log.get());
    std::string actual;
    char line[160];
    while (std::fgets(line, sizeof(line), log.get())) actual += line;
    if (actual != "uma_guest_read\t7\t1048576\t0\t4\n"
                  "uma_guest_read\t7\t1048576\t0\t1\n"
                  "uma_guest_read\t7\t1048576\t2\t2\n")
        throw std::runtime_error("instruction trace mismatch: " + actual);
}

// Tiny local control. Both paths execute the same 64 loads and backward
// branch per quantum. Timings are diagnostic and never a pass threshold.
void sample(bool watch) {
    std::unique_ptr<std::FILE, decltype(&std::fclose)> log(std::tmpfile(), std::fclose);
    if (!log) throw std::runtime_error("missing timing stream");
    auto cpu = unicorn();
    cpu->map(code, page, 5);
    cpu->map(data, page, 6);
    cpu->protect_data(data, page, 6);
    std::vector<uint8_t> program;
    for (unsigned i = 0; i < 64; ++i) program.insert(program.end(), {0x8b, 0x07});
    program.insert(program.end(), {0xe9, 0x7b, 0xff, 0xff, 0xff});
    cpu->write(code, program);
    cpu->write(data, std::array<uint8_t, 4>{42});
    const auto thread = cpu->create({.rip = code, .rdi = data});
    if (watch) watch_uma_outputs(*cpu, 1, std::array{GpuWriteRange{data, 4}}, log.get());
    std::array<long long, 100> times{};
    const auto limit = Clock::now() + std::chrono::seconds(2);
    for (unsigned i = 0; i < times.size() + 5; ++i) {
        const auto start = Clock::now();
        const auto result = cpu->run(thread, 65, limit);
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
        if (result.reason != Reason::budget || result.state.rax != 42 || result.state.rip != code)
            throw std::runtime_error("unexpected control workload");
        if (i >= 5) times[i - 5] = ns;
    }
    std::rewind(log.get());
    unsigned count = 0;
    char line[128];
    while (std::fgets(line, sizeof(line), log.get())) ++count;
    if (count != (watch ? 105 * 64 : 0)) throw std::runtime_error("wrong load count");
    std::ranges::sort(times);
    long long total = 0;
    for (auto t : times) total += t;
    std::printf("watch=%d mean_ns=%lld p95_ns=%lld worst_ns=%lld reads=%u\n",
                int(watch), total / 100, times[94], times.back(), count);
}
}

int main() try {
    std::unique_ptr<std::FILE, decltype(&std::fclose)> log(std::tmpfile(), std::fclose);
    if (!log) throw std::runtime_error("cannot create diagnostic stream");
    UmaReads reads(log.get());
    auto expect = [&](std::initializer_list<GpuWriteRange> ranges) {
        if (!std::ranges::equal(reads.ranges(), ranges, [](const auto& a, const auto& b) {
                return a.address == b.address && a.size == b.size && !a.virtual_ticket;
            }))
            throw std::runtime_error("incorrect live ranges");
    };

    // No successful publication on a cancelled submission.
    reads.access(100, 32, false);
    expect({});
    reads.publish(1, 100, 32);
    reads.publish(2, 108, 16);
    reads.publish(3, 108, 8);
    reads.access(114, 5, true);
    expect({{100, 8}, {108, 6}, {119, 5}, {124, 8}});
    reads.access(106, 20, false);
    reads.access(119, 1, false);
    reads.access(100, 32, true);
    reads.access(100, 32, false);
    expect({});

    reads.publish(4, UINT64_MAX - 3, 4);
    reads.publish(5, UINT64_MAX, 2);
    reads.publish(6, 0, 0);
    reads.publish(0, 0, 8);
    reads.access(UINT64_MAX, 2, true);
    reads.access(UINT64_MAX, 2, false);
    reads.access(UINT64_MAX, 1, false);
    reads.access(UINT64_MAX, 1, true);
    reads.publish(7, 0, 1);
    reads.access(0, 1, false);
    expect({{0, 1}, {UINT64_MAX - 3, 3}});

    std::rewind(log.get());
    std::string actual;
    char line[160];
    while (std::fgets(line, sizeof(line), log.get())) actual += line;
    if (actual != "uma_guest_read\t1\t100\t6\t2\n"
                  "uma_guest_read\t3\t108\t0\t6\n"
                  "uma_guest_read\t2\t108\t11\t5\n"
                  "uma_guest_read\t1\t100\t24\t2\n"
                  "uma_guest_read\t2\t108\t11\t1\n"
                  "uma_guest_read\t4\t18446744073709551612\t3\t1\n"
                  "uma_guest_read\t7\t0\t0\t1\n")
        throw std::runtime_error("incorrect guest read attribution");
    instruction_reads(false);
    instruction_reads(true);
    for (bool watch : {false, true, true, false}) sample(watch);
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
