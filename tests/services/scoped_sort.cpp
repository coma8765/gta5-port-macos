#include "scoped_qsort.hpp"
#include <chrono>
#include <cstdio>
#include <random>

using namespace ps5;
using runtime::live_profile::ScopedQsort;
using services::ScopedSort;
using Limit = ScopedSort::Limit;

namespace {
constexpr uint64_t code = 0x400000, stack = 0x500000, top = stack + 4096;
constexpr uint64_t base = 0x100000003;
constexpr auto caller = code + 256, stub = code + 512;

// Spill both arguments, zero-extend the keys, then return -1 or SETG.
constexpr uint8_t ascending_u16[]{
    0x48,0x89,0x7c,0x24,0xf8, 0x48,0x89,0x74,0x24,0xf0,
    0x48,0x8b,0x44,0x24,0xf8, 0x48,0x8b,0x4c,0x24,0xf0,
    0x0f,0xb7,0x00, 0x0f,0xb7,0x09, 0x39,0xc8, 0x0f,0x8d,6,0,0,0,
    0xb8,0xff,0xff,0xff,0xff,0xc3, 0x39,0xc8, 0x0f,0x9f,0xc0,0x0f,0xb6,0xc0,0xc3};

void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("scoped_sort line " + std::to_string(line));
}

struct Case {
    size_t count, width;
    std::string_view pattern;
    Limit limit = Limit::automatic;
};

void exercise(cpu::Engine& e, const loader::Mapping& image, size_t key, Case c, bool benchmark) {
    const cpu::Registers args{.rsp=top-8, .rdi=base, .rsi=c.count, .rdx=c.width, .rcx=code};
    std::vector<uint8_t> input(c.count * c.width);
    std::mt19937 random(1606);
    for (size_t i = 0; i < c.count; ++i) {
        auto record = input.data() + i * c.width;
        uint32_t value = random();
        if (c.pattern == "ties") value %= 7;
        if (c.pattern == "sorted") value = i;
        if (c.pattern == "reverse") value = c.count - 1 - i;
        std::memcpy(record, &value, key);
        for (size_t j = key; j < c.width; ++j) record[j] = uint8_t(i + j);
    }

    // Drive the checked callback state machine with the same unsigned relation.
    e.write(base, input);
    ScopedSort reference;
    reference.begin(e.memory(), args, c.limit);
    auto read = [&](uint64_t address) {
        uint32_t value{};
        std::memcpy(&value, input.data() + (address - base), key);
        return value;
    };
    size_t comparisons = 0;
    for (;;) {
        const auto [a,b] = reference.operands();
        const auto x = read(a), y = read(b);
        ++comparisons;
        if (reference.resume(e.memory(), (x > y) - (x < y))) break;
    }
    std::vector<uint8_t> expected(input.size()), actual(input.size());
    e.read(base, expected);

    ScopedQsort sort(c.limit);
    using Clock = std::chrono::steady_clock;
    Clock::duration elapsed{};
    const size_t rounds = benchmark ? std::max<size_t>(1, 200000 / comparisons) : 0;
    for (size_t i = 0; i <= rounds; ++i) {
        e.write(base, input);
        const auto start = Clock::now();
        const bool done = sort.begin(e, 0, args, caller, stack, top, stub, &image);
        if (i) elapsed += Clock::now() - start;
        check(done && !sort.active());
        e.read(base, actual);
        check(actual == expected);
    }
    if (benchmark)
        std::printf("%zu %zu %zu %s %zu %zu %.2f\n", key, c.count, c.width, c.pattern.data(),
                    comparisons, rounds, std::chrono::duration<double,std::nano>(elapsed).count() / rounds);
}
} // namespace

int main(int argc, char** argv) try {
    const bool benchmark = argc == 2 && std::string_view(argv[1]) == "--benchmark";
    check(argc == 1 || benchmark);
    for (size_t key : {2,4}) {
        auto engine = cpu::unicorn();
        auto& e = *engine;
        e.map(code, 4096, 5);
        e.map(stack, 4096, 6);
        e.map(base - 3, (8u << 20) + 4096, 6);
        e.write(top-8, std::bit_cast<std::array<uint8_t,8>>(caller));
        ScopedQsort::install(e, stub);
        const std::span<const uint8_t> body = key == 2 ? std::span<const uint8_t>(ascending_u16)
                                                       : std::span<const uint8_t>(services::ascending_u32_key);
        e.write(code, body);
        loader::Mapping image{};
        image.module.segments.push_back({0,code,body.size(),body.size(),5});
        const Case cases[]{
            {2,key,"reverse"}, {3,key+1,"ties"}, {17,4,"random"}, {64,4,"random"},
            {257,4,"random"}, {257,key+3,"ties"}, {257,17,"sorted"}, {257,17,"reverse"},
            {4097,13,"random"}, {65536,16,"random"}, {65536,128,"reverse",Limit::live}};
        for (auto c : cases) exercise(e, image, key, c, benchmark);
    }
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
