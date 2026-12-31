#include "../../src/cpu/arm_native.hpp"
#include "../../src/cpu/guest_integer.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string_view>
#include <thread>

using ps5::cpu::arm_native::WindowCache;
using ps5::cpu::FexMemory;
using ps5::cpu::GpuWriteRange;

namespace {
constexpr uint64_t page = 4096, base = 0x1000020000;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void contention() {
    using namespace ps5::cpu::integer;
    FexMemory memory;
    auto* p = memory.map(base, page, 6);
    std::memset(p, 0, 48);
    std::memset(p + 36, 0xff, 4);
    uint32_t probe = 1;
    check(!locked_fetch<Fetch::add>(base, p+1, probe) &&
          !locked_fetch<Fetch::add>(base+1, p, probe) && probe == 1, "unaligned host or guest");
    // One wrap in each direction exposes a carry or borrow into a guard.
    // Offset 20 gives the OR destination exactly four-byte alignment.
    std::memset(p+12, 0xa5, 16);
    p[13] = 0xf0;
    p[15] = 0x0f;
    std::memset(p+20, 0, 4);
    std::atomic<unsigned> progress[2][3]{};
    uint32_t returned[2][3]{};
    std::atomic<unsigned> ready{}, published[2]{};
    uint32_t seen_set[2]{}, seen_clear[2]{}, seen_flip[2]{};
    auto increment = [&] {
        uint64_t observed = 0;
        const unsigned self = ready++;
        while (ready != 2) std::this_thread::yield();
        for (unsigned i = 0; i < 16; ++i) {
            // Exactly i of the prior updates are ours. Seeing any peer
            // updates must also expose at least that many publications.
            auto record = [&](unsigned op, unsigned prior) {
                check(prior < 32 && prior >= i && prior - i <= progress[1-self][op].load(std::memory_order_relaxed),
                      "locked fetch ordering");
                returned[self][op] |= 1u << prior;
            };
            uint8_t inc = 1, dec = 1;
            progress[self][0].store(i+1, std::memory_order_relaxed);
            check(locked_fetch<Fetch::add>(base+13, p+13, inc), "byte increment");
            record(0, uint8_t(inc - 0xf0));
            progress[self][1].store(i+1, std::memory_order_relaxed);
            check(locked_fetch<Fetch::sub>(base+15, p+15, dec), "byte decrement");
            record(1, uint8_t(0x0f - dec));

            // Each thread sets its own half of the dword from low to high.
            uint32_t bits = 1u << (16*self + i);
            progress[self][2].store(i+1, std::memory_order_relaxed);
            check(locked_fetch<Fetch::bit_or>(base+20, p+20, bits), "dword OR");
            const unsigned mine = uint16_t(bits >> (16*self));
            const unsigned peer = uint16_t(bits >> (16*(1-self)));
            check(mine == (1u << i) - 1 && !(peer & (peer+1)), "dword OR old bits");
            record(2, std::popcount(bits));
        }
        // Both workers touch each bit once. Exactly one must see it set
        // in the returned old word, used by BTS and BTR to compute CF.
        for (unsigned i = 0; i < 32; ++i) {
            const uint32_t bit = 1u << i;
            uint32_t set = bit, clear = ~bit, flip = bit;
            check(locked_fetch<Fetch::bit_or>(base+32, p+32, set) &&
                  locked_fetch<Fetch::bit_and>(base+36, p+36, clear) &&
                  locked_fetch<Fetch::bit_xor>(base+40, p+40, flip), "locked bits");
            seen_set[self] |= set & bit;
            seen_clear[self] |= clear & bit;
            seen_flip[self] |= flip & bit;
            uint8_t byte = 1;
            uint16_t word = 1;
            check(locked_fetch<Fetch::add>(base+44, p+44, byte) &&
                  locked_fetch<Fetch::sub>(base+46, p+46, word), "narrow locked arithmetic");
        }
        for (unsigned i = 0; i < 1024;) {
            const auto old = observed;
            check(locked_cmpxchg(base, p, observed, old+1), "atomic grant");
            if (observed == old) {
                ++observed;
                ++i;
            }
        }
        // The failed CAS must observe at least our own increment. Every
        // peer increment it observes must also publish the preceding store.
        for (unsigned i = 1; i <= 1024; ++i) {
            published[self].store(i, std::memory_order_relaxed);
            uint32_t ticket = 1, now = UINT32_MAX;
            check(locked_fetch<Fetch::add>(base+8, p+8, ticket), "fetch add");
            check(locked_cmpxchg(base+8, p+8, now, 0), "mismatched CAS");
            check(now > ticket && now <= i + published[1-self].load(std::memory_order_relaxed),
                  "locked update ordering");
        }
    };
    std::thread worker(increment);
    increment();
    worker.join();
    // All 32 old values per operation must be accounted for exactly once.
    for (unsigned op = 0; op < 3; ++op)
        check((returned[0][op] | returned[1][op]) == UINT32_MAX, "lost or repeated locked fetch");
    uint32_t bits;
    std::memcpy(&bits, p+20, 4);
    check(p[13] == 0x10 && p[15] == 0xef && bits == UINT32_MAX, "lost byte or dword update");
    for (unsigned i : {12,14,16,19,24}) check(p[i] == 0xa5, "locked fetch width");
    uint64_t total;
    uint32_t tickets;
    std::memcpy(&total, p, 8);
    std::memcpy(&tickets, p+8, 4);
    check(total == 2048 && tickets == 2048, "lost atomic update");
    for (auto* seen : {seen_set, seen_clear, seen_flip})
        check((seen[0] ^ seen[1]) == UINT32_MAX, "incorrect atomic old value");
    uint32_t words[3];
    std::memcpy(words, p+32, sizeof(words));
    check(words[0] == UINT32_MAX && !words[1] && !words[2], "lost bit update");
    uint16_t word;
    std::memcpy(&word, p+46, sizeof(word));
    check(p[44] == 64 && !p[45] && word == uint16_t(-64), "narrow update or neighbor");
}

void boundaries() {
    FexMemory m;
    FexMemory::Window w;
    auto* ram = m.map(base, 2 * page, 6);
    auto* adjacent = m.map(base + 2 * page, page, 6);
    check(!w.access<false>(m, base, 0), "empty");
    check(w.access<false>(m, base, 1) == ram, "cold");
    check(w.access<true>(m, base + page - 1, 32) == ram + page - 1, "page crossing");
    check(!w.access<true>(m, base - 1, 2) && !w.access<true>(m, base + 2 * page - 1, 2),
          "overrun or joined adjacent allocation");
    check(!w.access<true>(m, UINT64_MAX, 2) && !w.access<false>(m, base, UINT32_MAX),
          "overflow");
    check(w.access<true>(m, base + 2 * page, 1) == adjacent, "adjacent");
    m.map(0, page, 6);
    check(w.access<false>(m, 0, page) && !w.access<true>(m, UINT64_MAX, 2), "zero");
    constexpr auto limit = uint64_t{1} << 47;
    auto* edge = m.map(limit - page, 2 * page, 6);
    check(w.access<true>(m, limit - 1, 1) == edge + page - 1 &&
          !w.access<false>(m, limit - 1, 2) && !w.access<true>(m, limit, 1), "upper limit");
    for (unsigned elf = 0; elf < 8; ++elf) {
        const auto addr = base + (elf + 1) * 256 * page;
        auto* bytes = m.map(addr, page, elf);
        check(w.access<false>(m, addr, 8) == ((elf == 4 || elf == 6) ? bytes : nullptr),
              "read permissions");
        check(w.access<true>(m, addr, 8) == (elf == 6 ? bytes : nullptr), "write permissions");
    }
}

void revocation() {
    FexMemory m;
    FexMemory::Window a, b;
    auto* bytes = m.map(base, 4 * page, 6);
    auto epoch = m.text_epoch();
    check(a.access<true>(m, base, 4) == bytes, "initial write");
    *a.access<true>(m, base, 4) = 19;
    check(*b.access<false>(m, base, 1) == 19, "alias");
    const auto mid = base + page;
    m.protect(mid, page, 4);
    check(m.text_epoch() != epoch, "protection epoch");
    check(!a.access<true>(m, mid - 1, 2) && !b.access<true>(m, mid, 1), "stale write");
    check(b.access<false>(m, mid - 1, 2) && !b.access<true>(m, mid, 1), "mixed grants");
    check(b.access<true>(m, mid - 1, 1) && !b.access<true>(m, mid, 1), "neighbor grant");
    m.protect(base, 4 * page, 6);
    check(b.access<true>(m, mid, 1) && a.access<false>(m, mid, 2), "upgrade");
    m.fence_gpu_pages(std::array<GpuWriteRange, 1>{{{mid + 7, 1}}});
    check(!a.access<false>(m, mid, 1) && !b.access<true>(m, mid - 1, 2), "fenced");
    check(a.access<true>(m, base, 1) && !a.access<false>(m, mid, 1), "fenced refill");
    m.fence_gpu_pages(std::array<GpuWriteRange, 1>{{{base, 8, 1}}});
    check(!a.access<true>(m, base, 1) && b.access<true>(m, mid, 1), "replacement fence");
    m.release_gpu_pages();
    check(a.access<true>(m, base, 1) && b.access<false>(m, base, 1), "release");
    epoch = m.text_epoch();
    m.discard_unpublished(base, 4 * page);
    check(m.text_epoch() != epoch && !a.access<true>(m, base, 1), "rollback");
    epoch = m.text_epoch();
    m.map(base, 4 * page, 5);
    check(m.text_epoch() != epoch && !b.access<false>(m, base, 1), "new text");
    epoch = m.text_epoch();
    m.bump_text_epoch();
    check(m.text_epoch() != epoch, "host code publication");
    std::optional<FexMemory> engine(std::in_place);
    auto* own = engine->map(base, page, 6);
    check(a.access<true>(*engine, base, 1) == own && !a.access<true>(m, base, 1), "owner");
    engine.emplace();
    check(!a.access<true>(*engine, base, 1), "owner replacement");
}

void temporary_gpu_ranges() {
    constexpr auto mid = base + page;
    const std::array blocked{GpuWriteRange{mid + 7, 1}};
    const std::array other{GpuWriteRange{base, 1}};
    FexMemory m;
    auto* bytes = m.map(base, 2 * page, 6);
    FexMemory::Window window;
    uint64_t fills{};
    auto read = [&] { return window.access<false>(m, mid, 8, &fills); };
    auto write = [&] { return window.access<true>(m, mid - 1, 2, &fills); };
    check(write() == bytes + page - 1, "initial cross-page grant");

    for (bool clear_watch_first : {false, true}) {
        m.fence_gpu_pages(blocked);
        m.watch_gpu_reads(blocked);
        if (clear_watch_first) m.watch_gpu_reads({});
        else m.release_gpu_pages();
        check(!read() && !write(), "remaining GPU restriction");
        bytes[page] = 37;
        if (clear_watch_first) m.release_gpu_pages();
        else m.watch_gpu_reads({});
        fills = 0;
        check(read() == bytes + page && *read() == 37 && write() == bytes + page - 1 &&
              !fills, "restore unchanged translation and observe current bytes");
    }

    // A grant obtained under one restriction cannot survive a replacement.
    m.fence_gpu_pages(other);
    check(read() == bytes + page, "unfenced read");
    m.fence_gpu_pages(blocked);
    check(!read(), "replacement fence");
    m.fence_gpu_pages({});
    check(write() == bytes + page - 1, "writable after release");

    m.watch_gpu_reads(blocked);
    m.protect(mid, page, 4);
    m.watch_gpu_reads({});
    check(!write() && read() == bytes + page, "protection changed during watch");
    m.watch_gpu_reads(other);
    m.unmap_data(base, 2 * page, [] {});
    m.watch_gpu_reads({});
    check(!read(), "unmapped during watch");
    auto* replacement = m.map(base, 2 * page, 6);
    check(write() == replacement + page - 1, "remapped after release");
    m.fence_gpu_pages(blocked);
    m.discard_unpublished(base, 2 * page);
    m.map(base, 2 * page, 5);
    m.release_gpu_pages();
    check(!read() && !write(), "rollback during fence");
}

void indexed_windows() {
    FexMemory m;
    WindowCache cache;
    constexpr auto peer = base + 128*page, conflict = base + 256*page;
    auto* a = m.map(base, 2*page, 6);
    auto* b = m.map(conflict, page, 4);
    check(&cache.select(base) == &cache.select(base+page-1) &&
          &cache.select(base) == &cache.select(conflict), "page index");
    for (unsigned j = 1; j < 256; ++j)
        check(&cache.select(base) != &cache.select(base+j*page), "short index period");
    auto* peer_bytes = m.map(peer, page, 4);
    uint64_t refills{};
    for (unsigned i = 0; i < 4; ++i) {
        check(cache.access<true>(m, base, 8, &refills) == a &&
              cache.access<false>(m, peer, 8, &refills) == peer_bytes, "independent grants");
    }
    check(refills == 2 && !cache.access<true>(m, peer, 8), "peer reuse or rights");
    auto read = [&](uint64_t addr) { return cache.access<false>(m, addr, 8); };
    auto write = [&](uint64_t addr) { return cache.access<true>(m, addr, 8); };
    check(write(base) == a && !write(conflict) && read(conflict) == b &&
          write(base) == a && !read(conflict+page-7), "collision or bounds");
    check(!write(conflict), "read-only alternate");
    check(write(base+page) == a+page && write(base+page-4) == a+page-4, "alias warmup");
    write(base+page-4)[4] = 42;
    check(*read(base+page) == 42, "cached alias value");
    m.protect(base+page, page, 4);
    check(!write(base+page) && !write(base+page-4) && read(base+page-4) == a+page-4,
          "cross-page revocation");
    check(read(conflict) == b, "alternate after protection");
    m.fence_gpu_pages(std::array{GpuWriteRange{conflict+3, 1}});
    check(write(base) == a && !read(conflict), "fenced alternate");
    m.fence_gpu_pages(std::array<GpuWriteRange, 1>{{{base+3, 1}}});
    check(!read(base) && read(peer) == peer_bytes && read(conflict) == b && !write(base), "fenced collision");
    m.release_gpu_pages();
    m.unmap_data(peer, page, [] {});
    check(!read(peer), "stale peer grant");
    check(write(base) == a && read(conflict) == b, "warm alternate");
    m.unmap_data(conflict, page, [] {});
    check(write(base) == a && !read(conflict), "unmapped alternate");
    b = m.map(conflict, page, 6);
    check(write(base) == a && write(conflict) == b, "remapped alternate");
    *b = 17;
    check(*read(conflict) == 17, "remapped value");
    m.discard_unpublished(base, 2*page);
    check(!read(base) && !read(base+page) && read(conflict) == b, "stale cache");
}

void stride_windows() {
    static_assert(sizeof(WindowCache) == 256 * sizeof(FexMemory::Window));
    for (unsigned stride : {128, 256, 257}) {
        for (unsigned offset : {0, 95, 219}) {
            FexMemory m;
            WindowCache cache;
            uint64_t refills{};
            std::array<uint8_t*, 8> hosts;
            auto address = [&](unsigned i) { return base + (offset + i*stride)*page; };
            for (unsigned i = 0; i < hosts.size(); ++i)
                hosts[i] = m.map(address(i), page, 6);
            for (unsigned pass = 0; pass < 2; ++pass) {
                for (unsigned i = 0; i < hosts.size(); ++i) {
                    auto addr = address(i) + pass;
                    check(cache.access<false>(m, addr, 8, &refills) == hosts[i]+pass,
                          "stride translation");
                }
                check(refills == hosts.size(), "stride conflict");
            }
        }
    }
}

void differential() {
    FexMemory m;
    FexMemory::Window w;
    WindowCache cache;
    constexpr unsigned count = 64;
    auto* raw = m.map(base, count * page, 6);
    std::mt19937 random(7351);
    for (unsigned step = 0; step < 100000; ++step) {
        const auto addr = base + random() % (count * page);
        const auto width = 1u << (random() % 6);
        if (step % 401 == 0) m.protect(addr - addr % page, page, (random() & 1) ? 4 : 6);
        if (step % 733 == 0) m.fence_gpu_pages(std::array<GpuWriteRange, 1>{{{addr, 1}}});
        if (step % 911 == 0) m.release_gpu_pages();
        const auto* read = w.access<false>(m, addr, width);
        check(read == cache.access<false>(m, addr, width), "indexed read");
        check(read == m.ordinary_read(addr, width), "read differs from checked memory");
        auto* write = w.access<true>(m, addr, width);
        check(write == cache.access<true>(m, addr, width), "indexed write");
        check(write == m.lookup(addr, width, 6), "write differs from checked memory");
        if (write) {
            std::memset(write, 0xab, width);
            check(raw[addr - base + width - 1] == 0xab, "last byte");
        }
    }
}

// Pointer chasing serializes the next load on its predecessor. The host
// baseline uses the same guest addresses and only subtracts the fixed base.
template<unsigned mode>
[[gnu::noinline]] uint64_t chase(FexMemory& m, uint8_t* bytes, uint64_t addr, unsigned n) {
    FexMemory::Window window;
    for (unsigned i = 0; i < n; ++i) {
        const uint8_t* p;
        if constexpr (mode == 0) p = bytes + (addr - base);
        if constexpr (mode == 1) p = m.ordinary_read(addr, 8);
        if constexpr (mode == 2) p = window.access<false>(m, addr, 8);
        if constexpr (mode != 0)
            if (!p) throw std::runtime_error("invalid chase");
        std::memcpy(&addr, p, 8);
    }
    return addr;
}

void measure(unsigned size) {
    FexMemory m;
    auto* bytes = m.map(base, size, 6);
    std::vector<uint64_t> order(size / 8);
    std::iota(order.begin(), order.end(), 0);
    std::shuffle(order.begin(), order.end(), std::mt19937(445));
    for (size_t i = 0; i < order.size(); ++i) {
        uint64_t next = base + 8 * order[(i + 1) % order.size()];
        std::memcpy(bytes + 8 * order[i], &next, 8);
    }
    constexpr unsigned n = 1000003;
    using Clock = std::chrono::steady_clock;
    constexpr std::array run{chase<0>, chase<1>, chase<2>};
    std::array<std::array<double, 9>, 3> samples;
    for (unsigned round = 0; round < 10; ++round) {
        auto start = base + 8 * order[round];
        for (unsigned k = 0; k < 3; ++k) {
            auto i = (k + round) % 3;
            auto begin = Clock::now();
            auto result = run[i](m, bytes, start, n);
            auto elapsed = std::chrono::duration<double, std::nano>(Clock::now() - begin);
            check(result == base + 8 * order[(n + round) % order.size()], "chase mismatch");
            if (round) samples[i][round - 1] = elapsed.count() / n;
        }
    }
    for (auto& data : samples) std::sort(data.begin(), data.end());
    std::printf("%u KiB, median ns/dependent load, host %.3f, checked %.3f, window %.3f\n",
                size / 1024, samples[0][4], samples[1][4], samples[2][4]);
}

// Each node has its own allocation. Compare the same 256 slots with
// and without the alternate probe, using the identical dependency chain.
template<bool Alternate>
[[gnu::noinline]] uint64_t indexed_chase(FexMemory& m, uint64_t addr, unsigned n) {
    WindowCache cache;
    for (unsigned j = 0; j < n; ++j) {
        const uint8_t* p;
        if constexpr (Alternate) p = cache.access<false>(m, addr, 8);
        else p = cache.select(addr).access<false>(m, addr, 8);
        check(p != nullptr, "index chase access");
        std::memcpy(&addr, p, 8);
    }
    return addr;
}

template<size_t Pages = 8>
void measure_index(const char* label, unsigned stride) {
    FexMemory memory;
    std::array<uint64_t, Pages> order;
    for (unsigned j = 0; j < order.size(); ++j) order[j] = base + j*stride*page;
    std::shuffle(order.begin(), order.end(), std::mt19937(445));
    for (unsigned j = 0; j < order.size(); ++j) {
        auto* p = memory.map(order[j], page, 6);
        std::memcpy(p, &order[(j+1)%order.size()], 8);
    }
    constexpr std::array run{indexed_chase<false>, indexed_chase<true>};
    constexpr unsigned n = 500009;
    std::array<std::array<double, 9>, run.size()> samples;
    using Clock = std::chrono::steady_clock;
    for (unsigned round = 0; round < 10; ++round) {
        for (unsigned k = 0; k < run.size(); ++k) {
            const auto i = (k+round)%run.size();
            const auto begin = Clock::now();
            auto result = run[i](memory, order[round%order.size()], n);
            const auto elapsed = std::chrono::duration<double, std::nano>(Clock::now()-begin);
            check(result == order[(round+n)%order.size()], "index chase mismatch");
            if (round) samples[i][round-1] = elapsed.count()/n;
        }
    }
    for (auto& row : samples) std::sort(row.begin(), row.end());
    std::printf("%s median ns/dependent load, primary %.3f, alternate %.3f\n",
                label, samples[0][4], samples[1][4]);
}
}

int main(int argc, char** argv) {
    contention();
    boundaries();
    revocation();
    temporary_gpu_ranges();
    differential();
    indexed_windows();
    stride_windows();
    if (argc == 2 && std::string_view(argv[1]) == "--benchmark") {
        measure(32768);
        measure(4 * 1024 * 1024);
        measure_index("locality", 16);
        measure_index("adjacent pages", 1);
        measure_index<2>("128-page pair", 128);
        measure_index<160>("160-page cycle", 1);
        measure_index("stride 128", 128);
        measure_index("stride 256", 256);
        measure_index("stride 257", 257);
    }
}
