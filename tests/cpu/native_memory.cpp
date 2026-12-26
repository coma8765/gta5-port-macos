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

void host_inspection() {
    FexMemory m;
    auto read = [&](uint64_t addr, uint64_t size, const uint8_t* expected, bool inspection=false) {
        bool privileged = !inspection;
        check(m.host_read(addr,size,privileged) == expected && privileged == inspection,
              "wrong host pointer or inspection privilege");
    };
    // Both addresses use the same region-cache index and data TLB slot.
    constexpr auto conflict = base + 256*page;
    auto* text = m.map(base,2*page,1);
    auto* data = m.map(conflict,2*page,6);
    read(conflict,8,data);
    read(base,8,nullptr); // cold X-only miss leaves the region available
    read(base,8,text,true);
    read(conflict,8,data);
    read(base+page-8,8,text+page-8,true);
    read(base+page-7,8,nullptr);
    read(base,0,nullptr);
    read(base,UINT64_MAX,nullptr);
    check(!m.lookup(base,1,4) && !m.ordinary_read(base,1) && !m.lookup(base,1,2),
          "inspection granted guest access");
    check(m.lookup(base,1,1)==text,"execute tag");
    read(base,1,text,true);
    check(!m.lookup(base,1,4),"execute tag granted data access");
    read(conflict,8,data); // refill data and evict the cached region
    read(base,8,nullptr);
    read(base,8,text,true);
    m.fence_gpu_pages(std::array<GpuWriteRange,1>{{{conflict+17,1}}});
    read(conflict,8,nullptr);
    read(conflict+page-1,2,nullptr);
    check(m.text(base)==text,"reprime after fenced collision");
    read(base,8,text,true);
    m.release_gpu_pages();
    read(conflict+page-1,2,data+page-1);

    // Keep two owners live at one guest address, then revoke and replace
    // the first backing. No caller may retain the old host pointer.
    FexMemory other;
    auto* alternate = other.map(base,page,1);
    check(m.text(base)==text && other.text(base)==alternate,"owner setup");
    bool privileged = false;
    check(other.host_read(base,8,privileged)==alternate && privileged,"wrong owner");
    read(base,8,text,true);
    m.discard_unpublished(base,2*page);
    read(base,8,nullptr);
    for (unsigned rights : {3u,2u,0u,5u,7u,4u,6u,1u}) {
        auto* p = m.map(base,page,rights);
        const auto* readable = (rights & 4) ? p : nullptr;
        read(base,8,readable);
        read(base,8,rights==1 ? p : readable,rights==1);
        check(m.lookup(base,8,4)==readable,"host inspection changed ordinary read permission");
        m.discard_unpublished(base,page);
    }
    constexpr auto limit = uint64_t{1}<<47;
    auto* high = m.map(limit,page,1);
    check(m.text(limit)==high,"upper bound setup");
    read(limit,1,nullptr);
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
    host_inspection();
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
    }
}
