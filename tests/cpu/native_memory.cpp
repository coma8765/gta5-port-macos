#include "../../src/cpu/arm_native.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <optional>
#include <random>
#include <stdexcept>
#include <string_view>

using ps5::cpu::arm_native::PageCache;
using ps5::cpu::arm_native::WindowCache;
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

void page_cache_boundaries() {
    PageCache cache;
    std::optional<FexMemory> owner(std::in_place);
    // A view ends before any mapping or permission change. The cache itself
    // survives a dispatch, including replacement of the owner in place.
    auto expect = [&](uint64_t addr, unsigned width, uint8_t* read = nullptr, bool rw = false) {
        PageCache::View view{*owner, cache};
        check(view.access<false>(addr, width) == read, "page cache read");
        check(view.access<true>(addr, width) == (rw ? read : nullptr), "page cache write");
        check(view.access<false>(addr, width) == read, "page cache read after write probe");
    };
    constexpr auto limit = uint64_t{1} << 47;
    expect(0, 1);
    expect(1, 1);
    expect(page, 1);
    expect(page+1, 1);
    expect(UINT64_MAX, 1);
    auto* bytes = owner->map(0, 3*page, 6);
    auto* next = owner->map(3*page, page, 6);
    auto* edge = owner->map(limit-page, 2*page, 6);
    expect(0, page, bytes, true);
    expect(0, 0);
    expect(0, UINT32_MAX);
    expect(page, 8, bytes+page, true);
    expect((uint64_t{1} << 63) | page, 8);
    expect(limit | page, 8);
    expect(1, 3*page-1, bytes+1, true);
    expect(3*page-1, 2);
    expect(3*page, 1, next, true);
    expect(limit-1, 1, edge+page-1, true);
    expect(limit-1, 2);
    expect(limit, 1);
    expect(UINT64_MAX, 2);

    owner->protect(page, page, 4);
    expect(page, 1, bytes+page);
    expect(page-1, 2, bytes+page-1);
    expect(0, 3*page, bytes);
    expect(0, 1, bytes, true);
    owner->protect(page, page, 6);
    expect(page, 1, bytes+page, true);
    owner->fence_gpu_pages(std::array<GpuWriteRange,1>{{{page+17, 1}}});
    expect(page, 1);
    expect(page-1, 2);
    expect(1, 3*page-1);
    owner->release_gpu_pages();
    expect(page, 1, bytes+page, true);
    owner->discard_unpublished(0, 3*page);
    expect(page, 1);
    owner->map(page, page, 5);
    expect(page, 1);
    expect(3*page, 1, next, true);
    owner.emplace();
    expect(3*page, 1);
    expect(3*page, 1, owner->map(3*page, page, 4));
}

void page_cache_collisions() {
    FexMemory m;
    FexMemory::Window reference;
    PageCache cache;
    constexpr auto stride = 256*page;
    m.map(base, 3*page, 6);
    for (unsigned elf = 0; elf < 8; ++elf) m.map(base+(elf+1)*stride, page, elf);
    std::mt19937 random(53041);
    constexpr unsigned widths[]{0,1,2,4,8,16,32,256,4096,4097,8193,UINT32_MAX};
    for (unsigned epoch = 0; epoch < 128; ++epoch) {
        m.protect(base+page, page, (random() & 1) ? 4 : 6);
        PageCache::View view{m, cache};
        for (unsigned j = 0; j < 256; ++j) {
            const auto start = base + (j%2 ? (1+random()%8)*stride : 0);
            const auto addr = start + (random() & 1 ? random()%page : page-1-random()%16);
            const auto width = widths[random()%std::size(widths)];
            const auto* r = view.access<false>(addr, width);
            const auto* w = view.access<true>(addr, width);
            check(r == reference.access<false>(m, addr, width) &&
                  w == reference.access<true>(m, addr, width), "page cache collision mismatch");
        }
    }
}

void differential() {
    FexMemory m;
    FexMemory::Window w;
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
        check(read == m.ordinary_read(addr, width), "read differs from checked memory");
        auto* write = w.access<true>(m, addr, width);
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
}

int main(int argc, char** argv) {
    boundaries();
    revocation();
    differential();
    indexed_windows();
    page_cache_boundaries();
    page_cache_collisions();
    if (argc == 2 && std::string_view(argv[1]) == "--benchmark") {
        measure(32768);
        measure(4 * 1024 * 1024);
        measure_index("locality", 16);
        measure_index("adjacent pages", 1);
        measure_index("page conflict", 256);
        measure_index("fold conflict", 257);
    }
}
