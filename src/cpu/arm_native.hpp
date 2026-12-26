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

// A page selects a candidate, never an unchecked address.
template<class Slot = FexMemory::Window>
class WindowCache {
    std::array<Slot, 128> slots;
public:
    Slot& select(uint64_t address) {
        return slots[(address >> 12) % slots.size()];
    }
    void clear() { slots.fill({}); }
};

// Epochs change only between exclusive native dispatches. A grant has
// room for 16 bytes at every offset below its limit. Zero denies access.
class DispatchCache {
    struct Grant {
        uint64_t start{}, read16{}, write16{};
        uint8_t* host{};
    };
    static_assert(sizeof(Grant) == sizeof(FexMemory::Window));
    WindowCache<Grant> slots;
    uint64_t epoch{};

    template<bool Write>
    [[gnu::noinline]] uint8_t* slow(FexMemory& memory, uint64_t address, unsigned width) {
        auto& slot = slots.select(address);
        const auto bound = Write ? slot.write16 : slot.read16;
        const auto offset = address - slot.start;
        // Retain exact-width hits for wider groups and the last 15 bytes.
        if (bound && width && width <= bound + 15 && offset <= bound + 15 - width)
            return slot.host + offset;
        FexMemory::Window w;
        auto* p = w.access<Write>(memory, address, width);
        if (p) {
            // Install only a checked extent of this owner. In particular a
            // read across mixed pages cannot authorize a later store.
            const auto limit = w.size >= 16 ? w.size - 15 : 0;
            slot = {w.start, limit, w.grant == epoch ? limit : 0, w.host};
        }
        return p;
    }
public:
    // One Machine owns this view. No mapping change, service or GPU
    // callback can run until the dispatch returns and destroys the view.
    class View {
        FexMemory& memory;
        DispatchCache& cache;
    public:
        View(FexMemory& m, DispatchCache& c) : memory(m), cache(c) {
            if (cache.epoch != m.window_epoch()) {
                cache.slots.clear();
                cache.epoch = m.window_epoch();
            }
        }
        View(const View&) = delete;
        template<bool Write>
        [[nodiscard]] uint8_t* access(uint64_t address, unsigned width) const {
            if (width && width <= 16) {
                const auto& slot = cache.slots.select(address);
                const auto offset = address - slot.start;
                if (offset < (Write ? slot.write16 : slot.read16)) return slot.host + offset;
            }
            return cache.slow<Write>(memory, address, width);
        }
        template<class Visitor>
        void borrow_writable(uint64_t address, Visitor visit) const {
            const auto& slot = cache.slots.select(address);
            if (slot.write16 && address - slot.start < slot.write16 + 15)
                visit(slot.start, slot.write16 + 15, slot.host);
        }
    };
};

// No generated program can select a host pointer. A guest target must match
// an entry compiled into this binary and the immutable text generation.
class Dispatcher {
    uint64_t generation{};
    bool valid{};
    std::vector<Entry> table;
    DispatchCache windows;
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
