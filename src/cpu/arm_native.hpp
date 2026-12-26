#pragma once
#include "fex_memory.hpp"
#include <array>
#include <span>
#include <memory>
#include <unordered_map>

namespace ps5::cpu::arm_native {
struct Machine;
// Internal register convention for generated blocks only. Every direct
// edge, resume wrapper and indirect function pointer must agree.
#if defined(__aarch64__) && defined(__clang__)
// Apple Clang 21 with ASan uses a frame-base register across the
// indirect call that a preserve_none block is allowed to clobber.
#if __has_attribute(preserve_none) && !__has_feature(address_sanitizer)
#define PS5_ARM_BLOCK __attribute__((preserve_none))
#endif
#endif
#ifndef PS5_ARM_BLOCK
#define PS5_ARM_BLOCK
#endif
using Block = void (PS5_ARM_BLOCK *)(Machine&);
struct Entry { uint64_t pc; Block run; };

// Index by guest page for both data and stack misses. A slot is only
// a hint. Window::access still checks the full range, epoch and rights.
class WindowCache {
    std::array<FexMemory::Window, 128> slots;
public:
    FexMemory::Window& select(uint64_t address) {
        return slots[(address >> 12) % slots.size()];
    }
};

// One view per native dispatch. Only the engine owner can change mappings,
// permissions or GPU fences, and only between dispatches. As with the stack
// extents, a view must end before returning ownership to the caller.
class PageCache {
    static constexpr uint64_t page = 4096;
    struct Grant { uint64_t base; uint8_t* host; };
    static constexpr size_t slots = 128;
    std::array<Grant, slots> reads{}, writes{};
    uint64_t generation{};
    WindowCache windows;

    static constexpr size_t index(uint64_t addr) { return addr / page % slots; }
public:
    class View {
        FexMemory& memory;
        PageCache& cache;

        template<bool Write>
        [[gnu::noinline]] uint8_t* miss(uint64_t addr, unsigned width) const {
            auto& window = select(addr);
            const auto offset = addr % page;
            if (!width || width > page - offset)
                return window.access<Write>(memory, addr, width);
            const auto base = addr - offset;
            auto* p = window.access<Write>(memory, base, page);
            if (!p) return nullptr;
            // A store also requires read permission. A read only seeds
            // the write bank if the entire window already permits writes.
            const auto slot = index(addr);
            cache.reads[slot] = {base, p};
            if constexpr (Write) cache.writes[slot] = {base, p};
            else window.borrow_writable(memory, [&](uint64_t, uint64_t, uint8_t*) {
                cache.writes[slot] = {base, p};
            });
            return p + offset;
        }
    public:
        View(FexMemory& owner, PageCache& pages) : memory(owner), cache(pages) {
            if (cache.generation == owner.data_generation()) return;
            cache.reads.fill({});
            cache.writes.fill({});
            // An empty grant names a page that selects a different slot.
            // Page zero selects slot zero, so give that slot page one.
            static_assert(slots > 1);
            cache.reads[0].base = cache.writes[0].base = page;
            cache.generation = owner.data_generation();
        }
        View(const View&) = delete;
        FexMemory::Window& select(uint64_t addr) const { return cache.windows.select(addr); }

        template<bool Write>
        [[nodiscard]] uint8_t* access(uint64_t addr, unsigned width) const {
            if (width && width <= page) {
                const auto& grant = (Write ? cache.writes : cache.reads)[index(addr)];
                const auto offset = addr - grant.base;
                if (offset <= page - width) return grant.host + offset;
            }
            return miss<Write>(addr, width);
        }
    };
};

// No generated program can select a host pointer. A guest target must match
// an entry compiled into this binary and the immutable text generation.
class Dispatcher {
    uint64_t generation{};
    bool valid{};
    std::vector<Entry> table;
    PageCache pages;
    // Keep the layout independent of private build definitions.
    std::unique_ptr<class PrivateTrace> trace;
    bool validate(FexMemory&);
    struct Residual { uint64_t calls{}, retired{}, empty{}; };
    std::unordered_map<uint64_t, Residual> residuals;
public:
    uint64_t probes{}, entries{}, charges{}, blocks{}, validations{}, rejected{}, ticks{};
    struct Links {
        uint64_t frames{}, returns{}, hits{};
        uint64_t regions{}, region_blocks{}, region_charges{};
        uint64_t offset_probes{}, offset_refreshes{}, offset_misses{}, offset_reuses{}, offset_groups{};
    } links;
    bool trace_links{};
    Dispatcher();
    static std::span<const uint64_t> warm_sites();
    bool validate_generation(FexMemory&);
    ~Dispatcher();
    void fallback(uint64_t pc, uint64_t retired);
    void report_fallbacks(uint64_t frame);
    Block lookup(uint64_t pc) const;
    uint64_t execute(Block, FexMemory&, uint64_t* regs, void* xmm, void* high,
                     uint32_t& mxcsr, uint16_t& modified,
                     uint32_t& flags, uint64_t& pc, uint64_t limit, uint64_t stop,
                     uint64_t service, uint8_t& cancel);
};
}
