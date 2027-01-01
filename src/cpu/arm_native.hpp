#pragma once
#include "fex_memory.hpp"
#include "arm_transitions.hpp"
#include "native_program.hpp"
#include <algorithm>
#include <array>
#include <span>
#include <memory>
#include <string>
#include <unordered_map>

namespace ps5::cpu::arm_native {
struct Machine;
struct X87Bank;
struct ScalarRun;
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
// a hint. Window checks the full range, epoch and rights.
template<size_t Count>
class WindowTable {
    std::array<FexMemory::Window, Count> slots;
public:
    FexMemory::Window& select(uint64_t address) {
        return slots[(address >> 12) % slots.size()];
    }
};

// Static data accesses can use one spare slot on a conflict. Stack
// misses still select a single window to borrow its writable range.
class WindowCache : public WindowTable<256> {
    using Window = FexMemory::Window;
    template<bool Write>
    [[gnu::noinline]] uint8_t* resolve(FexMemory& memory, uint64_t address, unsigned width,
                                       uint64_t* refills) {
        auto& primary = select(address);
        if (primary.current(memory)) {
            // XOR the low page byte with an odd displacement. Its upper
            // seven bits come from the next page byte, so 256-page strides
            // spread out without ever selecting the primary itself.
            auto& other = select(address ^ ((address >> 7) | (1ULL << 12)));
            if (auto* p = other.probe<Write>(memory, address, width)) return p;
            // Never displace an unrelated live grant in the alternate.
            if (!other.current(memory)) return other.miss<Write>(memory, address, width, refills);
        }
        return primary.miss<Write>(memory, address, width, refills);
    }
public:
    template<bool Write>
    [[nodiscard]] uint8_t* access(FexMemory& memory, uint64_t address, unsigned width,
                                  uint64_t* refills=nullptr) {
        if (auto* p = select(address).probe<Write>(memory, address, width)) return p;
        return resolve<Write>(memory, address, width, refills);
    }
};

// Trusted bindings for a linked program. Entry and span ordinals are
// their indices in these tables. Machine is private to this adapter.
struct Span { uint64_t pc; std::span<const uint8_t> bytes; };
struct Program {
    std::span<const Span> text;
    std::span<const Entry> code;
    std::span<const uint64_t> hints{};
    std::span<const Span> bridge_text{};
    std::span<const Entry> bridges{};
    ProgramDescriptor descriptor{};
    std::span<const Relocation> relocations{};
    // Borrowed from the same linked owner. The serialized descriptor still
    // identifies the main image, independent of these guest libraries.
    std::span<const Image> libraries{};
    std::span<const Callback> callbacks{};

    bool compatible() const;
    bool matches(std::span<const Span>, FexMemory&) const;
};

// No generated program can select a host pointer. A guest target must match
// an entry compiled into this binary and the immutable text generation.
class Dispatcher {
    // The aliasing owner pins all backing tables and code, and is released
    // after the last indexed entry and grant. Built-in tables are static.
    std::shared_ptr<const Program> pin;
    std::vector<const Program*> candidates;
    void bind(std::span<const Program>);
    uint64_t execute_resolved(Block, FexMemory&, uint64_t* regs, void* xmm, void* high,
                              uint32_t& mxcsr, uint16_t& modified, uint32_t& flags,
                              uint64_t& pc, uint64_t limit, uint64_t stop, uint64_t service,
                              uint8_t& cancel, bool scoped_ss, bool owned, ScalarRun*, X87Bank*, uint64_t fs);
    uint64_t generation{};
    const Program* selected{};
    const Program* admitted{};
    uint64_t owner_generation{};
    Block owned_lookup(uint64_t) const;
    std::vector<Entry> table;
    WindowCache windows;
    // Keep the layout independent of private build definitions.
    std::unique_ptr<class PrivateTrace> trace;
    bool index(const Program&);
    struct Residual { uint64_t calls{}, retired{}, empty{}; };
    std::unordered_map<uint64_t, Residual> residuals;
public:
    uint64_t probes{}, entries{}, charges{}, blocks{}, validations{}, rejected{}, ticks{};
    // Cumulative owner diagnostics. No per-site state or frame resets.
#ifdef PS5_ARM_CHECKED_AUDIT
    bool audit{};
#endif
    struct Progress {
        uint64_t missing{}, zero{}, steps{}, reentries{}, dynamic_misses{}, refusals{};
    } progress;
    struct Links {
        uint64_t frames{}, returns{}, hits{};
        uint64_t regions{}, region_blocks{}, region_charges{};
        uint64_t offset_probes{}, offset_refreshes{}, offset_misses{}, offset_reuses{}, offset_groups{};
#ifdef PS5_ARM_DISPATCH_STATS
        uint64_t local{}, tails{}, lookup_hits{}, lookup_misses{};
        struct Transfers {
            uint64_t graph_local{}, fused_local{}, tails{}, dynamic{}, budget{}, refusals{};
            uint64_t graph_entries{}, graph_charges{}, resume_steps{};
        } transfers;
#endif
    } links;
#ifdef PS5_ARM_DISPATCH_STATS
    const char* exit{};
    struct DispatchTrace {
        uint64_t outer{}, entries{}, retries{}, reference{};
        std::string events;
        void record(char event) {
            // Never present a truncated frame as complete evidence.
            constexpr size_t capacity = 1 << 22;
            if (events.size() < capacity) events.push_back(event);
            else events.front() = '?';
        }
    } dispatch;
#endif
#ifdef PS5_ARM_MEMORY_STATS
    FexMemory::NativeStats memory_stats;
    bool arena_probed{};
    void report_memory(uint64_t frame);
#endif
#ifdef PS5_ARM_WINDOW_REPLAY
    std::unique_ptr<class WindowReplay> replay;
    void report_windows(uint64_t frame);
#endif
    Transitions transitions;
    bool trace_links{};
    bool data_offsets{};
    bool direct_memory{};
private:
    // Explicitly supplied (including null) pins never consult a catalog.
    bool resolve_module{};
public:
    Dispatcher();
    explicit Dispatcher(std::shared_ptr<const Program>);
    static std::span<const Program> linked_programs();
    static bool only_owner_programs();
    std::span<const uint64_t> warm_sites() const;
    bool validate_generation(FexMemory&);
    bool admit(FexMemory&);
    CallbackProof callback(const FexMemory&, CallbackTarget) const;
    // Limit reuse to proven data-only permission changes. Check each
    // image and keep the observation interval local to this executor.
    struct ImageWatch {
        std::shared_ptr<const cold::Mutations> changes;
        uint64_t serial{}, rights{}, epoch{};
        void observe(FexMemory& memory) {
            changes = memory.trace_mutations();
            serial = changes->serial;
            rights = changes->rights;
            epoch = memory.text_epoch();
        }
    };
    bool current(FexMemory& memory, ImageWatch& watch) {
        if (owner_generation == memory.text_epoch()) return true;
        if (!admitted) return false;
        const auto& desc = admitted->descriptor;
        auto unchanged = [&](const Image& image) {
            return watch.changes->since(watch.serial, image.base, image.base + image.size)
                == cold::Impact::disjoint;
        };
        if (owner_generation && owner_generation == generation && generation == watch.epoch &&
            selected == admitted && candidates.size() == 1 && desc.ownership == Ownership::owner &&
            watch.changes && watch.changes == memory.trace_mutations() &&
            watch.changes->serial - watch.serial == watch.changes->rights - watch.rights &&
            unchanged(desc.image) &&
            std::ranges::all_of(admitted->libraries, unchanged)) {
            // Discard every data grant even when the code remains valid.
            windows = {};
            owner_generation = generation = memory.text_epoch();
            watch.observe(memory);
            return true;
        }
        if (!admit(memory)) return false;
        watch.observe(memory);
        return true;
    }
    bool current(FexMemory& memory) {
        return owner_generation == memory.text_epoch() || (admitted && admit(memory));
    }
    // A checked step may refill as often as required, but must either
    // retire one instruction or return the precise recovery boundary.
    using Step = bool (*)(void*, Bank&);
    Exit run(Bank&, FexMemory&, uint64_t stop, uint64_t service, uint8_t& cancel,
             bool gpu_pending, bool scoped_ss, void* opaque, Step, ScalarRun* scalar = nullptr, X87Bank* x87 = nullptr);
    ~Dispatcher();
    void fallback(uint64_t pc, uint64_t retired);
    void report_fallbacks(uint64_t frame);
    Block lookup(uint64_t pc) const;
    uint64_t execute(Block, FexMemory&, uint64_t* regs, void* xmm, void* high,
                     uint32_t& mxcsr, uint16_t& modified,
                     uint32_t& flags, uint64_t& pc, uint64_t limit, uint64_t stop,
                     uint64_t service, uint8_t& cancel, bool scoped_ss = false, bool owned = false,
                     ScalarRun* scalar = nullptr, X87Bank* x87 = nullptr, uint64_t fs = 0);
};
}
