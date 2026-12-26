#include "../../src/cpu/arm_native.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string_view>

using ps5::cpu::arm_native::WindowCache;
using ps5::cpu::arm_native::DispatchCache;
using ps5::cpu::FexMemory;
using ps5::cpu::GpuWriteRange;

namespace {
constexpr uint64_t page = 4096, base = 0x1000020000;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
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

// Re-enter between probes to exercise invalidation and owner replacement.
struct Reentered {
    DispatchCache bank;
    template<bool Write>
    uint8_t* probe(FexMemory& memory, uint64_t address, unsigned width) {
        return DispatchCache::View(memory, bank).access<Write>(address, width);
    }
};

void dispatch_windows() {
    using View = DispatchCache::View;
    FexMemory m;
    Reentered w;
    auto* bytes = m.map(base, 2 * page, 6);
    constexpr auto mid = base + page, end = mid + page, alias = base + 128 * page;
    auto* other = m.map(alias, page, 4);
    m.map(end, page, 6);
    {
        View v(m, w.bank);
        check(v.access<true>(base, 8) == bytes, "warm write");
        check(v.access<false>(base, 16) == bytes, "fast read");
        check(v.access<true>(mid - 1, 16) == bytes + page - 1, "crossing");
        check(!v.access<false>(base, 0) && !v.access<true>(base, UINT32_MAX), "invalid width");
        check(!v.access<true>(base-1, 2) && !v.access<false>(UINT64_MAX, 2), "offset underflow");
        for (unsigned width = 1; width <= 32; ++width) {
            check(v.access<true>(end - width, width) == bytes + 2*page - width, "exact end");
            check(!v.access<false>(end - width, width+1), "adjacent allocation");
        }
        check(v.access<false>(alias, 8) == other && !v.access<true>(alias, 1), "read-only collision");
        check(v.access<true>(base, 16) == bytes, "writable collision");
        bool borrowed = false;
        v.borrow_writable(base, [&](uint64_t at, uint64_t size, uint8_t* host) {
            borrowed = at == base && size == 2*page && host == bytes;
        });
        check(borrowed, "stack borrowing");
    }
    bytes[0] = 42;
    const auto* shared = w.probe<false>(m, base, 1);
    check(shared && *shared == 42, "cached a value");
    m.protect(mid, page, 4);
    check(!w.probe<true>(m, mid, 1), "stale permission");
    check(w.probe<false>(m, mid-4, 8) && !w.probe<true>(m, mid, 1), "mixed read upgraded");
    check(w.probe<true>(m, mid-1, 1) && !w.probe<true>(m, mid-1, 2), "mixed boundary");
    m.protect(mid, page, 6);
    check(w.probe<true>(m, mid, 1), "upgrade");
    m.fence_gpu_pages(std::array<GpuWriteRange, 1>{{{mid+8, 8, 1}}});
    check(!w.probe<false>(m, mid, 1) && !w.probe<true>(m, mid-1, 2), "GPU fence");
    m.release_gpu_pages();
    check(w.probe<true>(m, mid, 8), "GPU release");
    m.discard_unpublished(base, 2 * page);
    check(!w.probe<false>(m, mid, 1), "rollback");
    for (unsigned elf = 0; elf < 8; ++elf) {
        auto* remap = m.map(base, page, elf);
        check(w.probe<false>(m, base, 16) == ((elf == 4 || elf == 6) ? remap : nullptr), "ELF read");
        check(w.probe<true>(m, base, 4) == (elf == 6 ? remap : nullptr), "ELF write");
        m.discard_unpublished(base, page);
    }
    std::optional<FexMemory> owner(std::in_place);
    constexpr auto limit = uint64_t{1} << 47;
    auto* high = owner->map(limit-page, 2 * page, 6);
    check(w.probe<true>(*owner, limit-16, 16) == high + page - 16 &&
          !w.probe<false>(*owner, limit, 1) && !w.probe<true>(*owner, limit-1, 2), "noncanonical");
    owner.emplace();
    check(!w.probe<false>(*owner, limit-16, 1), "replaced engine");
}

void indexed_windows() {
    FexMemory m;
    WindowCache cache;
    constexpr auto conflict = base + 128*page;
    auto* a = m.map(base, 2*page, 6);
    auto* b = m.map(conflict, page, 4);
    check(&cache.select(base) == &cache.select(base+page-1) &&
          &cache.select(base) == &cache.select(conflict), "page index");
    for (unsigned j = 1; j < 128; ++j)
        check(&cache.select(base) != &cache.select(base+j*page), "short index period");
    auto read = [&](uint64_t addr) { return cache.select(addr).access<false>(m, addr, 8); };
    auto write = [&](uint64_t addr) { return cache.select(addr).access<true>(m, addr, 8); };
    check(write(base) == a && !write(conflict) && read(conflict) == b &&
          write(base) == a && !read(conflict+page-7), "collision or bounds");
    check(write(base+page) == a+page && write(base+page-4) == a+page-4, "alias warmup");
    m.protect(base+page, page, 4);
    check(!write(base+page) && !write(base+page-4) && read(base+page-4) == a+page-4,
          "cross-page revocation");
    m.fence_gpu_pages(std::array<GpuWriteRange, 1>{{{base+3, 1}}});
    check(!read(base) && read(conflict) == b && !write(base), "fenced collision");
    m.release_gpu_pages();
    check(write(base) == a, "released collision");
    m.discard_unpublished(base, 2*page);
    check(!read(base) && !read(base+page) && read(conflict) == b, "stale cache");
}

void all_slots() {
    FexMemory m;
    DispatchCache bank;
    constexpr auto bytes = 128 * page;
    auto* data = m.map(0, bytes, 6);
    auto* other = m.map(bytes, bytes, 4);
    {
        DispatchCache::View view(m, bank);
        for (uint64_t at = 0; at < bytes; at += page)
            check(view.access<true>(at, 16) == data+at, "warm all slots");
        for (uint64_t at = 0; at < bytes; at += page)
            check(view.access<false>(at+bytes, 8) == other+at &&
                  !view.access<true>(at+bytes, 8) &&
                  view.access<true>(at, 1) == data+at, "full alias cycle");
    }
    m.protect(0, bytes, 4);
    {
        DispatchCache::View view(m, bank);
        for (uint64_t at = 0; at < bytes; at += page) {
            check(!view.access<true>(at, 8) && view.access<false>(at, 8) == data+at,
                  "all slots revoked");
            view.borrow_writable(at, [](auto...) { throw std::runtime_error("stale borrow"); });
        }
    }
    m.protect(0, bytes, 6);
    DispatchCache::View view(m, bank);
    for (uint64_t at = 0; at < bytes; at += page)
        check(view.access<true>(at, 16) == data+at, "all slots restored");
}

void differential() {
    FexMemory m;
    FexMemory::Window w;
    DispatchCache bank;
    constexpr unsigned count = 64;
    auto* raw = m.map(base, count * page, 6);
    std::mt19937 random(7351);
    for (unsigned step = 0; step < 100000; ++step) {
        const auto addr = base + random() % (count * page);
        const auto width = 1u << (random() % 6);
        if (step % 401 == 0) m.protect(addr - addr % page, page, (random() & 1) ? 4 : 6);
        if (step % 733 == 0) m.fence_gpu_pages(std::array<GpuWriteRange, 1>{{{addr, 1}}});
        if (step % 911 == 0) m.release_gpu_pages();
        DispatchCache::View view(m, bank);
        const auto* read = w.access<false>(m, addr, width);
        check(read == m.ordinary_read(addr, width), "read differs from checked memory");
        check(read == view.access<false>(addr, width), "dispatch read");
        auto* write = w.access<true>(m, addr, width);
        check(write == m.lookup(addr, width, 6), "write differs from checked memory");
        check(write == view.access<true>(addr, width), "dispatch write");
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

// Shared data and instruction order for all three index schemes. Each
// node lives in a separate allocation, so a collision forces a refill.
template<unsigned Mode>
[[gnu::noinline]] uint64_t indexed_chase(FexMemory& m, uint64_t addr, unsigned n) {
    WindowCache page_cache;
    std::array<FexMemory::Window, Mode == 0 ? 8 : 128> other;
    for (unsigned j = 0; j < n; ++j) {
        FexMemory::Window& entry = [&]() -> FexMemory::Window& {
            if constexpr (Mode == 0) return other[(addr >> 16) & 7];
            if constexpr (Mode == 1) return page_cache.select(addr);
            return other[((addr >> 12) ^ (addr >> 20)) & 127];
        }();
        const auto* p = entry.access<false>(m, addr, 8);
        check(p != nullptr, "index chase access");
        std::memcpy(&addr, p, 8);
    }
    return addr;
}

void measure_index(const char* label, unsigned stride) {
    // Eight distinct pages. Stride 16 is hot in all indexes. Strides
    // 1, 256 and 257 cause old, page and folded conflicts respectively.
    FexMemory memory;
    std::array<uint64_t, 8> order;
    for (unsigned j = 0; j < order.size(); ++j) order[j] = base + j*stride*page;
    std::shuffle(order.begin(), order.end(), std::mt19937(445));
    for (unsigned j = 0; j < order.size(); ++j) {
        auto* p = memory.map(order[j], page, 6);
        std::memcpy(p, &order[(j+1)%order.size()], 8);
    }
    constexpr std::array run{indexed_chase<0>, indexed_chase<1>, indexed_chase<2>};
    constexpr unsigned n = 500009;
    std::array<std::array<double, 9>, 3> samples;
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
    std::printf("%s median ns/dependent load, old %.3f, page %.3f, folded %.3f\n",
                label, samples[0][4], samples[1][4], samples[2][4]);
}

// Use the same 128 guest pages, allocation layout and permissions in
// both owners. Their backing words differ to detect a missed reset.
struct LegacyView {
    FexMemory& memory;
    WindowCache<>& cache;
    template<bool Write> uint8_t* access(uint64_t address, unsigned width) {
        return cache.select(address).access<Write>(memory, address, width);
    }
};

template<class View, class Cache>
[[gnu::noinline]] uint64_t part(Cache& cache, FexMemory& m, uint64_t addr, unsigned loads) {
    View view{m, cache};
    for (unsigned i = 0; i < loads; ++i) {
        auto* p = view.template access<false>(addr, 8);
        check(p != nullptr, "dispatch chase");
        std::memcpy(&addr, p, 8);
    }
    return addr;
}

void measure_dispatch() {
    FexMemory owners[2];
    std::array<uint64_t,128> order{};
    for (unsigned j = 0; j < order.size(); ++j) order[j] = base + j*page;
    std::shuffle(order.begin(), order.end(), std::mt19937(968));
    for (unsigned k = 0; k < 2; ++k) {
        for (unsigned j = 0; j < order.size(); ++j) {
            auto* p = owners[k].map(order[j], page, 6);
            std::memcpy(p, &order[(j+1+k)%order.size()], 8);
        }
    }
    using Clock = std::chrono::steady_clock;
    constexpr unsigned count = 8191;
    // Zero loads isolates the view setup and clearing work. One and 63
    // also include dependent reads and any compulsory refills.
    for (bool reset : {false,true}) for (unsigned loads : {0u, 1u, 63u}) {
        WindowCache<> old;
        DispatchCache bank;
        std::array<std::array<double,9>,2> samples;
        for (unsigned round = 0; round < 10; ++round) {
            for (unsigned k = 0; k < 2; ++k) {
                const auto mode = (round + k) % 2;
                auto addr = order[round];
                const auto begin = Clock::now();
                for (unsigned j = 0; j < count; ++j) {
                    auto& owner = owners[reset ? j%2 : 0];
                    addr = mode ? part<DispatchCache::View>(bank, owner, addr, loads)
                                : part<LegacyView>(old, owner, addr, loads);
                }
                const auto ns = std::chrono::duration<double, std::nano>(Clock::now()-begin);
                const auto steps = loads * (count + (reset ? count/2 : 0));
                check(addr == order[(round+steps)%order.size()], "dispatch owner mismatch");
                if (round) samples[mode][round-1] = ns.count()/count;
            }
        }
        for (auto& row : samples) std::sort(row.begin(), row.end());
        std::printf("128 pages, %s, %u loads, median ns/dispatch, page %.3f, proof %.3f\n",
                    reset ? "alternate owners" : "stable owner", loads, samples[0][4], samples[1][4]);
    }
}
}

int main(int argc, char** argv) {
    dispatch_windows();
    all_slots();
    boundaries();
    revocation();
    differential();
    indexed_windows();
    if (argc == 2 && std::string_view(argv[1]) == "--benchmark") {
        measure(32768);
        measure(4 * 1024 * 1024);
        measure_index("locality", 16);
        measure_index("adjacent pages", 1);
        measure_index("page conflict", 256);
        measure_index("fold conflict", 257);
        measure_dispatch();
    }
}
