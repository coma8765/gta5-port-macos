#include "../../src/cpu/fex_memory.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string_view>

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

void fenced_windows() {
    FexMemory m;
    FexMemory::Window w;
    auto* bytes = m.map(base, 12 * page, 6);
    m.map(base + 12 * page, page, 6);
    auto grant = [&](uint64_t at, unsigned width, unsigned first, unsigned last) {
        check(w.access<false>(m, base + at, width) == bytes + at, "fenced load");
        bool seen = false;
        w.borrow_writable(m, [&](uint64_t start, uint64_t size, uint8_t* host) {
            seen = true;
            check(start == base + first * page && size == (last-first)*page &&
                  host == bytes + first * page, "incorrect writable extent");
        });
        check(seen, "missing writable extent");
    };
    auto revoked = [&] {
        w.borrow_writable(m, [](auto...) { check(false, "stale writable extent"); });
    };
    // Include two disjoint ranges sharing a page, a crossing range, an
    // exactly aligned end, a virtual ticket and an adjacent allocation.
    m.fence_gpu_pages(std::array{GpuWriteRange{base + 2*page + 3, 2},
        GpuWriteRange{base + 2*page + 40, 8, 7}, GpuWriteRange{base + 6*page - 1, 2},
        GpuWriteRange{base + 9*page - 1, 1}, GpuWriteRange{base + 12*page, 1}});
    grant(0, 8, 0, 2);
    grant(4*page - 4, 8, 3, 5);
    grant(7*page, 1, 7, 8);
    grant(12*page - 1, 1, 9, 12);
    for (unsigned i : {2, 5, 6, 8, 12}) {
        check(!w.access<false>(m, base + i*page, 1) &&
              !w.access<true>(m, base + i*page - 1, 2), "fenced page escaped");
    }
    m.fence_gpu_pages(std::array{GpuWriteRange{base + 12 * page, 1}});
    revoked();
    grant(0, 1, 0, 12);
    m.protect(base + 4 * page, page, 4);
    revoked();
    check(w.access<false>(m, base + 4*page - 1, 2) && !w.access<true>(m, base + 4*page, 1),
          "mixed permissions with fences");
    revoked();
    m.release_gpu_pages();
    revoked();
}

// Model page visibility independently of fill, lookup and gpu_page.
void fence_differential(unsigned seed) {
    constexpr unsigned pages = 32;
    constexpr auto span = pages * page;
    FexMemory m;
    FexMemory::Window w;
    auto* bytes = m.map(base, span, 6);
    std::mt19937 rng(seed);
    for (unsigned pass = 0; pass < 1024; ++pass) {
        m.release_gpu_pages();
        m.protect(base, span, 6);
        std::array<bool, pages> blocked{}, readonly{};
        std::vector<GpuWriteRange> ranges;
        for (unsigned i = 0; i < pages; ++i) {
            if (blocked[i]) continue;
            if (rng()%5 == 0) {
                const auto start = i*page + rng()%page;
                const auto length = std::min<uint64_t>(span-start, 1 + rng()%(page+1));
                ranges.push_back({base + start, length});
                blocked[i] = blocked[(start+length-1)/page] = true;
            } else if ((pass & 1) && rng()%8 == 0) {
                m.protect(base+i*page, page, 4);
                readonly[i] = true;
            }
        }
        m.fence_gpu_pages(ranges);
        for (unsigned k = 0; k < 256; ++k) {
            const auto offset = rng()%span;
            const unsigned width = k%4 ? 1u << (rng()%9) : 1 + rng()%(2*page);
            bool read = width <= span-offset, write = read;
            if (read) for (auto i = offset/page; i <= (offset+width-1)/page; ++i) {
                read &= !blocked[i];
                write &= !blocked[i] && !readonly[i];
            }
            check(w.access<false>(m, base+offset, width) == (read ? bytes+offset : nullptr),
                  "random fenced read");
            check(w.access<true>(m, base+offset, width) == (write ? bytes+offset : nullptr),
                  "random fenced write");
            w.borrow_writable(m, [&](uint64_t start, uint64_t size, uint8_t* host) {
                check(start >= base && size && size <= span && start-base <= span-size &&
                      host == bytes + (start-base), "random grant bounds");
                for (auto i = (start-base)/page; i <= (start-base+size-1)/page; ++i)
                    check(!blocked[i] && !readonly[i], "random grant permission");
            });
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

enum class Layout { plain, detached, clipped, split, mixed };
void measure(unsigned size, Layout layout = Layout::plain) {
    FexMemory m;
    const bool inside = layout == Layout::clipped || layout == Layout::split;
    auto* bytes = m.map(base, size + (inside ? page : 0), 6);
    if (layout == Layout::detached) {
        m.map(base + size, page, 6);
        m.fence_gpu_pages(std::array{GpuWriteRange{base + size, 8}});
    } else if (inside) {
        const auto at = layout == Layout::split ? size/2 : size;
        m.fence_gpu_pages(std::array{GpuWriteRange{base + at, 1}});
    } else if (layout == Layout::mixed) {
        m.protect(base + size - page, page, 4);
    }
    std::vector<uint64_t> order(size / 8);
    std::iota(order.begin(), order.end(), 0);
    if (layout == Layout::split)
        for (auto& slot : order) if (slot >= order.size()/2) slot += page/8;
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
    constexpr const char* labels[]{"plain", "detached fence", "clipped fence", "split fence", "mixed permissions"};
    std::printf("%s, %u KiB, median ns/dependent load, host %.3f, checked %.3f, window %.3f\n",
                labels[unsigned(layout)], size / 1024, samples[0][4], samples[1][4], samples[2][4]);
}
}

int main(int argc, char** argv) {
    boundaries();
    revocation();
    fenced_windows();
    fence_differential(659);
    fence_differential(27011);
    differential();
    if (argc == 2 && std::string_view(argv[1]) == "--benchmark") {
        measure(32768);
        measure(32768, Layout::detached);
        measure(32768, Layout::clipped);
        measure(32768, Layout::split);
        measure(32768, Layout::mixed);
        measure(4 * 1024 * 1024);
    }
}
