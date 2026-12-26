#include "arm_native.hpp"
#include "arm_private_trace.hpp"
#include "guest_integer.hpp"
#include "arm_fp.hpp"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <cstdio>
#include <span>
#include <stdexcept>

namespace ps5::cpu::arm_native {
struct Span { uint64_t pc; std::span<const uint8_t> bytes; };
using integer::mask;
using integer::sext;
#ifdef PS5_EXPERIMENT_ARM_DISPATCH_EPOCH
// Only execute can bind its private cache, after validating the text.
// No callback may change the backing or rebind these slots until return.
class DispatchWindows {
    friend class Dispatcher;
#ifdef PS5_ARM_NATIVE_READ_STATS
    friend void with_dispatch_for_test(FexMemory&, const std::function<void()>&);
#endif
    WindowCache& cache;
    FexMemory& owner;
    bool& executing;

    static void require_idle(const FexMemory& memory, bool active) {
        if (active || memory.dispatch_active) throw std::logic_error("nested_native_dispatch");
    }

    DispatchWindows(WindowCache& slots, FexMemory& memory, uint64_t& epoch, bool& active)
        : cache(slots), owner(memory), executing(active) {
        // Epochs are unique even when an engine is rebuilt at the same address.
        if (epoch != owner.data_epoch) {
            cache = {};
            epoch = owner.data_epoch;
        }
        executing = owner.dispatch_active = true;
    }
    DispatchWindows(const DispatchWindows&) = delete;
    DispatchWindows& operator=(const DispatchWindows&) = delete;
public:
    ~DispatchWindows() { executing = owner.dispatch_active = false; }
    template<bool Write>
    uint8_t* access(uint64_t addr, unsigned size) const {
        return cache.select(addr).probe<Write, true>(owner, addr, size);
    }
    template<class Visitor>
    void borrow_writable(uint64_t addr, Visitor visit) const {
        cache.select(addr).borrow_writable(owner, visit);
    }
};
#ifdef PS5_ARM_NATIVE_READ_STATS
// Exercise the real grant lifetime around host-side fixture operations.
void with_dispatch_for_test(FexMemory& memory, const std::function<void()>& callback) {
    WindowCache slots;
    uint64_t epoch{};
    bool active{};
    DispatchWindows::require_idle(memory, active);
    DispatchWindows scope(slots, memory, epoch, active);
    callback();
}
#endif
#endif

struct Machine {
    FexMemory& memory;
#ifdef PS5_EXPERIMENT_ARM_DISPATCH_EPOCH
    DispatchWindows windows;
#else
    WindowCache& windows;
#endif
    uint64_t* r;
    uint8_t* xmm;
    uint8_t* high;
    uint32_t mxcsr;
    uint64_t pc, left, stop, service;
    uint32_t flags;
    uint8_t& cancel;
    uint16_t modified{};
    uint64_t blocks{};

    bool refused{};
    Dispatcher::Links* links{};
#ifdef PS5_ARM_TRACE_FRAME
    PrivateTrace* trace{};
#endif

    // Host-only prediction. The guest never supplies a code pointer. A
    // hint belongs to one validated Machine and cannot cross a dispatch.
    struct Hint { uint64_t slot, target; Block run; };

    Hint hints[8]{};
    unsigned depth{};
    void predict(uint64_t slot, uint64_t target, Block run) {
        if (depth == 8) depth = 0;
        hints[depth++] = {slot, target, run};
    }
    Block recall(uint64_t slot, uint64_t target) {
        if (links) ++links->returns;
        if (!depth) return nullptr;
        const auto& hint = hints[--depth];
        if (hint.slot == slot && hint.target == target) {
            if (links) ++links->hits;
            return hint.run;
        }
        depth = 0;
        return nullptr;
    }

    template<uint64_t Dispatcher::Links::*Counter>
    void offset_event() {
#ifdef PS5_ARM_OFFSET_STATS
        if (links) ++(links->*Counter);
#endif
    }

    void record_entry([[maybe_unused]] uint64_t start) {
#ifdef PS5_ARM_TRACE_FRAME
        if (trace) trace->record(start);
#endif
    }

    // Cold split entries can consume a short budget one instruction at
    // a time. The full stop, service and cancellation guards still apply.
    bool enter(uint64_t start, unsigned bytes, unsigned count) {
        if (left < count || stop - start < bytes || service - start < bytes ||
            std::atomic_ref(cancel).load(std::memory_order_relaxed)) return false;
        record_entry(start);
        ++blocks;
        return true;
    }
    void commit(uint64_t next, uint64_t remaining) { pc = next; left = remaining; }

    // Do not retry a declined fused access as a cold interior entry in
    // this dispatch. Publish the exact prefix to the caller first.
    void refuse(uint64_t next, uint64_t remaining) {
        commit(next, remaining);
        refused = true;
    }

    template<bool Write>
    uint8_t* ram(uint64_t addr, unsigned size) const {
#ifdef PS5_EXPERIMENT_ARM_DISPATCH_EPOCH
        return windows.access<Write>(addr, size);
#else
        return windows.select(addr).access<Write>(memory, addr, size);
#endif
    }
    // The graph knows the address, never the contents or permissions.
    // A single-page access can use the checked translation tag directly.
    struct FixedRead {
        uint64_t address;
        explicit operator uint64_t() const { return address; }
    };
    static FixedRead fixed_read(uint64_t addr) { return {addr}; }
    template<bool Write>
    const uint8_t* ram(FixedRead access, unsigned size) const {
        static_assert(!Write);
        constexpr uint64_t end = uint64_t{1} << 47;
        const auto addr = access.address;
        if (addr >= end || size > end - addr) return nullptr;
        if ((size != 4 && size != 8) || size > 4096 - addr % 4096)
            return ram<false>(addr, size);
        auto* p = memory.ordinary_read(addr, size);
#ifdef PS5_ARM_MEMORY_STATS
        auto& stats = *memory.native_stats;
        ++(size == 4 ? stats.ordinary4 : stats.ordinary8);
        if (!p) ++stats.ordinary_failures;
#endif
        return p;
    }
    // Borrow one RW extent per base register, scoped to this Machine.
    // Use separate slots because RBP need not point into the stack.
    // Neither survives a service or protection change. Treat both as
    // untrusted, including when used as general-purpose data pointers.
    struct {
        uint64_t start{}, size{};
        uint8_t* host{};
    } stack[2]{};
    template<bool Write, bool BP>
    [[gnu::noinline]] uint8_t* stack_miss(uint64_t addr, unsigned size) {
#ifdef PS5_ARM_MEMORY_STATS
        auto& stats = *memory.native_stats;
        const auto before = stats.window_hits;
#endif
        auto* p = ram<Write>(addr, size);
#ifdef PS5_ARM_MEMORY_STATS
        stats.stack_window_hits += stats.window_hits - before;
#endif
        if (p) {
            auto borrow = [&](uint64_t base, uint64_t bytes, uint8_t* host) {
                stack[BP] = {base, bytes, host};
            };
#ifdef PS5_EXPERIMENT_ARM_DISPATCH_EPOCH
            windows.borrow_writable(addr, borrow);
#else
            windows.select(addr).borrow_writable(memory, borrow);
#endif
        }
        return p;
    }
    template<bool Write, bool BP>
    uint8_t* stack_ram(uint64_t addr, unsigned size) {
        // Unsigned bounds cover wraparound and partial end accesses.
        // The empty initial grant cannot authorize any byte.
        const auto& slot = stack[BP];
        const auto offset = addr - slot.start;
        if (size && size <= slot.size && offset <= slot.size - size) {
#ifdef PS5_ARM_MEMORY_STATS
            ++memory.native_stats->stack_hits;
#endif
            return slot.host + offset;
        }
#ifdef PS5_ARM_MEMORY_STATS
        ++memory.native_stats->stack_misses;
#endif
        return stack_miss<Write, BP>(addr, size);
    }
    // A proof covers a single block and one host allocation. It cannot
    // outlive a service or permission change. Keep the guest address for
    // architectural alignment tests, including on the direct path.
    struct Direct {
        uint64_t address;
        uint8_t* host;
        unsigned width;
        bool writable;
        explicit operator uint64_t() const { return address; }
    };
    template<bool Resume>
    static auto operand(uint64_t addr, uint8_t* base, unsigned offset, unsigned width, bool writable) {
        if constexpr (Resume) return addr;
        else return Direct{addr, base + offset, width, writable};
    }
    template<bool Write>
#ifdef PS5_ARM_MEMORY_STATS
    uint8_t* ram(Direct access, unsigned size) const {
#else
    static uint8_t* ram(Direct access, unsigned size) {
#endif
        // The emitter supplies constants here. Even a mismatched lowering
        // cannot widen the grant or turn a read into a write.
        auto* p = size == access.width && (!Write || access.writable) ? access.host : nullptr;
#ifdef PS5_ARM_MEMORY_STATS
        ++(p ? memory.native_stats->direct_hits : memory.native_stats->direct_misses);
#endif
        return p;
    }
    bool read(auto addr, unsigned size, uint64_t& value) const {
        auto* p = ram<false>(addr, size);
        if (!p) return false;
        value = 0;
        std::memcpy(&value, p, size);
        return true;
    }
    bool write(auto addr, unsigned size, uint64_t value) const {
        auto* p = ram<true>(addr, size);
        if (!p) return false;
        std::memcpy(p, &value, size);
        return true;
    }
    // read() already zero-extended the last successful scalar load. Publish
    // exactly XMM and leave YMMH alone. The graph owns the sticky dirty bit.
    void publish_scalar(unsigned dst, uint64_t value) {
        const uint64_t lanes[2]{value, 0};
        std::memcpy(xmm + 16 * dst, lanes, sizeof(lanes));
    }
    // The engine has a single active owner. All YMM banks are resident.
    // Narrow SSE-delegated moves preserve YMMH in the checked reference.
    template<unsigned Width, bool Aligned>
    bool load_vec(auto addr, unsigned dst) {
        return load_vec<Width, Aligned>(modified, addr, dst);
    }
    template<unsigned Width, bool Aligned>
    bool load_vec(uint16_t& dirty, auto addr, unsigned dst) {
        if (Aligned && (uint64_t(addr) & 15)) return false;
        auto* p = ram<false>(addr, Width);
        if (!p) return false;
        auto* v = xmm + 16 * dst;
        // A scalar load zeroes the rest of XMM, preserving YMMH. Keep
        // the guest read narrow even at the last byte of a checked page.
#if defined(__aarch64__)
        static_assert(Width == 4 || Width == 8 || Width == 16);
        uint8x16_t value{};
        std::memcpy(&value, p, Width);
        std::memcpy(v, &value, sizeof(value));
#else
        std::memcpy(v, p, Width);
        if constexpr (Width < 16) std::memset(v + Width, 0, 16 - Width);
#endif
        dirty |= 1u << dst;
        return true;
    }
    template<unsigned Width, bool Aligned>
    bool store_vec(auto addr, unsigned src) const {
        if (Aligned && (uint64_t(addr) & 15)) return false;
        auto* p = ram<true>(addr, Width);
        if (!p) return false;
        std::memcpy(p, xmm + 16 * src, Width);
        return true;
    }
    void copy_vec(unsigned dst, unsigned src) {
        if (dst != src) std::memcpy(xmm + 16 * dst, xmm + 16 * src, 16);
        modified |= 1u << dst;
    }
    uint64_t logic(uint64_t value, unsigned bits) {
        return integer::logic(flags, value, bits);
    }
    uint64_t add(uint64_t a, uint64_t b, unsigned bits, bool sub = false, bool keepCarry = false) {
        return integer::add(flags, a, b, bits, sub, keepCarry);
    }
    bool cond(unsigned cc) const { return integer::cond(flags, cc); }
};
#include PS5_ARM_NATIVE_HEADER

static size_t hash_pc(uint64_t pc) { return (pc * 0x9e3779b97f4a7c15ULL) >> 20; }

Dispatcher::Dispatcher() : table(std::bit_ceil(std::size(arm_native::entries) * 2)) {
#ifdef PS5_ARM_TRACE_FRAME
    trace = PrivateTrace::create(PS5_ARM_TRACE_FRAME);
#endif
    for (auto e : arm_native::entries) {
        size_t slot = hash_pc(e.pc) & (table.size()-1);
        while (table[slot].run) slot = (slot+1) & (table.size()-1);
        table[slot] = e;
    }
}

Dispatcher::~Dispatcher() = default;

Block Dispatcher::lookup(uint64_t pc) const {
    size_t slot = hash_pc(pc) & (table.size()-1);
    while (table[slot].run) {
        if (table[slot].pc == pc) return table[slot].run;
        slot = (slot+1) & (table.size()-1);
    }
    return nullptr;
}

// Detailed diagnostics only. Bound per-frame storage even for cold code.
// Weight by actual guest work that stayed inside the fallback dispatcher.
void Dispatcher::fallback(uint64_t pc, uint64_t retired) {
    if (residuals.size() >= 8192 && !residuals.contains(pc)) pc = 0;
    auto& r = residuals[pc];
    ++r.calls;
    r.retired += retired;
    r.empty += !retired;
}

#ifdef PS5_ARM_MEMORY_STATS
void Dispatcher::report_memory(uint64_t frame) {
    auto& s = memory_stats;
    std::fprintf(stderr, "ARM_MEMORY %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
                 frame, s.charges, s.direct_hits, s.direct_misses, s.stack_hits, s.stack_misses,
                 s.window_hits, s.window_misses, s.window_failures, s.stack_window_hits,
                 s.ordinary4, s.ordinary8,
                 s.ordinary_fills, s.ordinary_failures, s.fills, s.region_searches);
    s = {};
}
#endif
void Dispatcher::report_fallbacks(uint64_t frame) {
    std::vector<std::pair<uint64_t, Residual>> top(residuals.begin(), residuals.end());
    const auto n = std::min<size_t>(12, top.size());
    std::partial_sort(top.begin(), top.begin()+n, top.end(), [](auto a, auto b) {
        if (a.second.retired != b.second.retired) return a.second.retired > b.second.retired;
        if (a.second.calls != b.second.calls) return a.second.calls > b.second.calls;
        return a.first < b.first;
    });
    for (size_t j = 0; j < n; ++j) {
        const auto& [pc, cost] = top[j];
        std::fprintf(stderr, "ARM_RESIDUAL %llu %llu %llu %llu %d\n",
                     frame, pc, cost.calls, cost.retired, int(lookup(pc) != nullptr));
    }
    // A single costly side exit and frequent short transitions are different
    // priorities. Include zero-progress calls such as refills in the latter.
    const auto count = std::min<size_t>(32, top.size());
    std::partial_sort(top.begin(), top.begin()+count, top.end(), [](const auto& a, const auto& b) {
        if (a.second.calls != b.second.calls) return a.second.calls > b.second.calls;
        return a.first < b.first;
    });
    for (size_t j = 0; j < count; ++j) {
        const auto& [pc, cost] = top[j];
        std::fprintf(stderr, "ARM_CALLSITE %llu %llu %llu %llu %llu %d\n",
                     frame, pc, cost.calls, cost.empty, cost.retired, int(lookup(pc) != nullptr));
    }
    std::fprintf(stderr, "ARM_LINKS %llu %llu %llu %llu\n",
                 frame, links.frames, links.returns, links.hits);
    std::fprintf(stderr, "ARM_REGIONS %llu %llu %llu %llu\n",
                 frame, links.regions, links.region_blocks, links.region_charges);
#ifdef PS5_ARM_OFFSET_STATS
    std::fprintf(stderr, "ARM_OFFSETS %llu %llu %llu %llu %llu %llu\n",
                 frame, links.offset_probes, links.offset_refreshes, links.offset_misses,
                 links.offset_reuses, links.offset_groups);
#endif
    residuals.clear();
#ifdef PS5_ARM_TRACE_FRAME
    if (trace) trace->boundary(frame);
#endif
}

std::span<const uint64_t> Dispatcher::warm_sites() {
#ifdef PS5_ARM_WARM_SITES
    static_assert(std::size(arm_native::warm_sites) <= 4096);
    return arm_native::warm_sites;
#else
    return {};
#endif
}

bool Dispatcher::validate_generation(FexMemory& memory) {
#ifdef PS5_EXPERIMENT_ARM_DISPATCH_EPOCH
    // Even invalid nested text must not replace the active validation state.
    DispatchWindows::require_idle(memory, executing);
#endif
    if (generation != memory.text_epoch()) {
        generation = memory.text_epoch();
        valid = validate(memory);
        if (!valid) ++rejected;
    }
    return valid;
}

bool Dispatcher::validate(FexMemory& memory) {
    ++validations;
    for (auto [pc, code] : spans) {
        while (!code.empty()) {
            const auto n = std::min<size_t>(4096 - pc % 4096, code.size());
            auto* raw = memory.text(pc);
            if (!raw || std::memcmp(raw, code.data(), n)) return false;
            pc += n;
            code = code.subspan(n);
        }
    }
    return true;
}

uint64_t Dispatcher::execute(Block b, FexMemory& memory, uint64_t* regs, void* xmm, void* high,
                             uint32_t& mxcsr, uint16_t& modified,
                             uint32_t& flags, uint64_t& pc, uint64_t limit, uint64_t stop,
                             uint64_t service, uint8_t& cancel) {
    if (!validate_generation(memory)) return 0;
#ifdef PS5_ARM_MEMORY_STATS
    struct Restore {
        FexMemory& owner;
        FexMemory::NativeStats* previous;
        ~Restore() { owner.native_stats = previous; }
    } restore{memory, memory.native_stats};
    memory.native_stats = &memory_stats;
#endif
    Machine m{memory,
#ifdef PS5_EXPERIMENT_ARM_DISPATCH_EPOCH
              DispatchWindows(windows, memory, window_epoch, executing),
#else
              windows,
#endif
              regs, static_cast<uint8_t*>(xmm), static_cast<uint8_t*>(high),
              mxcsr, pc, limit, stop, service, flags, cancel};
    if (trace_links) m.links = &links;
#ifdef PS5_ARM_TRACE_FRAME
    if (trace_links && trace && trace->active()) m.trace = trace.get();
#endif
    do {
        const auto before = m.left;
        b(m);
        if (before == m.left || !m.left || m.refused) break;
        // Dynamic returns are resolved inside native dispatch. Direct edges
        // are compulsory tail calls, including backward branches.
        b = lookup(m.pc);
    } while (b);
#ifdef PS5_ARM_TRACE_FRAME
    if (m.trace && m.blocks) m.trace->record(0);
#endif
    blocks += m.blocks;
    pc = m.pc;
    flags = m.flags;
    modified = m.modified;
    mxcsr = m.mxcsr;
#ifdef PS5_ARM_MEMORY_STATS
    memory_stats.charges += limit - m.left;
#endif
    charges += limit - m.left;
    entries += limit != m.left;
    return limit - m.left;
}
}
