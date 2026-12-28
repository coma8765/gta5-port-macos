#include "arm_native.hpp"
#ifdef PS5_ARM_WINDOW_REPLAY
#include "arm_window_replay.hpp"
#endif
#include "arm_private_trace.hpp"
#include "guest_integer.hpp"
#include "arm_fp.hpp"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <span>
#include <stdexcept>
#include <string_view>

namespace ps5::cpu::arm_native {
struct Span { uint64_t pc; std::span<const uint8_t> bytes; };
using integer::mask;
using integer::sext;
#ifdef PS5_ARM_MEMORY_SAMPLE
#define PS5_MEMORY_BOUNDARY [[gnu::noinline]]
#else
#define PS5_MEMORY_BOUNDARY
#endif
struct Machine {
    FexMemory& memory;
    WindowCache& windows;
    uint64_t* r;
    uint8_t* xmm;
    uint8_t* high;
    uint32_t mxcsr;
    uint64_t pc, left, stop, service;
    uint32_t flags;
    uint8_t& cancel;
    bool scoped_ss;
    bool data_offsets{};
    uint16_t modified{};
    uint64_t blocks{};

    bool refused{};
    Dispatcher::Links* links{};
#ifdef PS5_ARM_WINDOW_REPLAY
    WindowReplay* replay{};
#endif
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

    // Measure only the outer query. A stack miss or a fixed read may
    // reach the window and fill paths, which must not start another timer.
#ifdef PS5_ARM_MEMORY_STATS
    auto checked(FexMemory::NativeStats::Access& kind, unsigned payload, auto query) const {
        auto& s = *memory.native_stats;
        const auto fills = s.fills;
        const auto start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        auto* p = query();
        s.validation_ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
        ++kind.validations;
        kind.refills += s.fills - fills;
        kind.denials += !p;
        if (p && payload) kind.payload(payload);
        return p;
    }
#endif
    template<bool Write>
    PS5_MEMORY_BOUNDARY uint8_t* window(uint64_t addr, unsigned size) const {
#ifdef PS5_ARM_WINDOW_REPLAY
        if (replay) return replay->access<Write>(windows, memory, addr, size);
#endif
        return windows.select(addr).access<Write>(memory, addr, size);
    }
    struct Grant {
        uint64_t start{}, size{};
        uint8_t* host{};
        uint8_t* get(uint64_t addr, unsigned width) const {
            const auto offset = addr - start;
            return width && width <= size && offset <= size - width ? host + offset : nullptr;
        }
    };
    // A graph invocation has one owner. Rebinding after a register write
    // requires a new full-width check against the live guest address.
    // Only RW grants can serve either direction without checking rights.
    template<unsigned N>
    struct DataRanges {
        Grant slots[N]{};
        unsigned next{};
    };
    template<bool Write, unsigned N>
    uint8_t* window(uint64_t addr, unsigned size, DataRanges<N>& ranges) const {
        for (auto& slot : ranges.slots) {
            if (auto* p = slot.get(addr, size)) {
                assert(memory.check_direct(addr, size, Write) == p);
#ifdef PS5_ARM_MEMORY_STATS
                ++memory.native_stats->range_hits;
#endif
                return p;
            }
        }
#ifdef PS5_ARM_MEMORY_STATS
        ++memory.native_stats->range_misses;
#endif
        auto* p = window<Write>(addr, size);
        if (p) windows.select(addr).borrow_writable(memory, [&](uint64_t start, uint64_t bytes, uint8_t* host) {
            ranges.slots[ranges.next] = {start, bytes, host};
            ranges.next = (ranges.next + 1) % N;
        });
        return p;
    }
    template<unsigned N>
    struct DataAddress {
        DataRanges<N>& ranges;
        uint64_t addr;
        explicit operator uint64_t() const { return addr; }
    };
    template<unsigned N>
    static DataAddress<N> data_address(DataRanges<N>& ranges, uint64_t addr) { return {ranges, addr}; }
    template<bool Write, unsigned N>
    uint8_t* ram(DataAddress<N> access, unsigned size) const {
        if (!data_offsets) return window<Write>(access.addr, size);
        auto query = [&] { return window<Write>(access.addr, size, access.ranges); };
#ifdef PS5_ARM_MEMORY_STATS
        return checked(memory.native_stats->affine, size, query);
#else
        return query();
#endif
    }
    template<bool Write>
    uint8_t* ram(uint64_t addr, unsigned size) const {
#ifdef PS5_ARM_MEMORY_STATS
        if (data_offsets)
            return checked(memory.native_stats->arbitrary, size, [&] { return window<Write>(addr, size); });
#endif
        return window<Write>(addr, size);
    }
    template<bool Write, bool Stack = false, class... Cache>
    uint8_t* affine_ram(uint64_t base, int64_t disp, unsigned size, Cache&... ranges) const {
        const uint64_t addr = base + uint64_t(disp);
        auto query = [&]() -> uint8_t* {
            // Preserve guest modulo arithmetic in the checked sequence.
            // A speculative span must not rely on wrapping the anchor.
            if (data_offsets && (disp < 0 ? addr > base : addr < base)) return nullptr;
            auto* p = window<Write>(addr, size, ranges...);
            assert(!p || memory.check_direct(addr, size, Write) == p);
            return p;
        };
#ifdef PS5_ARM_MEMORY_STATS
        if (data_offsets) {
            auto& s = *memory.native_stats;
            return checked(Stack ? s.stack : s.affine, 0, query);
        }
#endif
        return query();
    }
    template<bool Write>
    PS5_MEMORY_BOUNDARY uint8_t* proven_ram(uint64_t base, int64_t disp, unsigned size) const {
        auto* p = affine_ram<Write>(base, disp, size);
#ifdef PS5_ARM_MEMORY_STATS
        auto& proof = memory.native_stats->proven;
        ++proof.validations;
        proof.denials += !p;
#endif
        return p;
    }
    template<bool Stack>
    void frame_payload([[maybe_unused]] unsigned size) const {
#ifdef PS5_ARM_MEMORY_STATS
        if (data_offsets) {
            auto& s = *memory.native_stats;
            (Stack ? s.stack : s.affine).payload(size);
        }
#endif
    }
    // The graph knows the address, never the contents or permissions.
    // A single-page access can use the checked translation tag directly.
    struct FixedRead {
        uint64_t address;
        explicit operator uint64_t() const { return address; }
    };
    static FixedRead fixed_read(uint64_t addr) { return {addr}; }
#ifdef PS5_ARM_FIXED_PAGES
    // A Machine exists for one owner dispatch. Mutation of permissions,
    // mappings and GPU fences requires a paused engine. Only successful
    // whole-page read grants live here, never a value or a write grant.
    mutable std::array<const uint8_t*, 8> page_grants{};
    template<uint64_t Address>
    struct PageRead {
        explicit operator uint64_t() const { return Address; }
    };
    template<uint64_t Address>
    static PageRead<Address> fixed_read() { return {}; }
    template<bool Write, uint64_t Address>
    const uint8_t* ram(PageRead<Address>, unsigned size) const;
#else
    template<uint64_t Address>
    static FixedRead fixed_read() { return {Address}; }
#endif
    template<bool Write>
    const uint8_t* ram(FixedRead access, unsigned size) const {
        static_assert(!Write);
#ifdef PS5_ARM_MEMORY_STATS
        if (data_offsets)
            return checked(memory.native_stats->fixed, size, [&] { return fixed_ram(access, size); });
#endif
        return fixed_ram(access, size);
    }
    PS5_MEMORY_BOUNDARY const uint8_t* fixed_ram(FixedRead access, unsigned size) const {
        constexpr uint64_t end = uint64_t{1} << 47;
#ifdef PS5_ARM_WINDOW_REPLAY
        if (replay) ++replay->stats.fixed;
#endif
        const auto addr = access.address;
        if (addr >= end || size > end - addr) return nullptr;
        if ((size != 4 && size != 8) || size > 4096 - addr % 4096) {
#ifdef PS5_ARM_WINDOW_REPLAY
            if (replay) {
                replay->before_excluded<false>(windows, memory, addr, size);
                return windows.select(addr).access<false>(memory, addr, size);
            }
#endif
            return window<false>(addr, size);
        }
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
    Grant stack[2]{};
    template<bool Write, bool BP>
    [[gnu::noinline]] uint8_t* stack_miss(uint64_t addr, unsigned size) {
#ifdef PS5_ARM_WINDOW_REPLAY
        if (replay) replay->before_excluded<Write>(windows, memory, addr, size);
#endif
        auto& window = windows.select(addr);
#ifdef PS5_ARM_MEMORY_STATS
        auto& stats = *memory.native_stats;
        const auto before = stats.window_hits;
#endif
        auto* p = window.access<Write>(memory, addr, size);
#ifdef PS5_ARM_MEMORY_STATS
        stats.stack_window_hits += stats.window_hits - before;
#endif
        if (p) window.borrow_writable(memory, [&](uint64_t base, uint64_t bytes, uint8_t* host) {
            stack[BP] = {base, bytes, host};
        });
        return p;
    }
    template<bool Write, bool BP>
    PS5_MEMORY_BOUNDARY uint8_t* stack_ram(uint64_t addr, unsigned size) {
#ifdef PS5_ARM_MEMORY_STATS
        if (data_offsets)
            return checked(memory.native_stats->stack, 0, [&] { return stack_lookup<Write, BP>(addr, size); });
#endif
        return stack_lookup<Write, BP>(addr, size);
    }
    template<bool Write, bool BP>
    uint8_t* stack_lookup(uint64_t addr, unsigned size) {
        // Unsigned bounds cover wraparound and partial end accesses.
        // The empty initial grant cannot authorize any byte.
#ifdef PS5_ARM_WINDOW_REPLAY
        if (replay) ++replay->stats.stack;
#endif
        if (auto* p = stack[BP].get(addr, size)) {
#ifdef PS5_ARM_MEMORY_STATS
            ++memory.native_stats->stack_hits;
#endif
            return p;
        }
#ifdef PS5_ARM_MEMORY_STATS
        ++memory.native_stats->stack_misses;
#endif
        return stack_miss<Write, BP>(addr, size);
    }
    // A proof covers a single block and one host allocation. It cannot
    // outlive a service or permission change. Keep the guest address for
    // architectural alignment tests, including on the direct path.
    template<bool Affine, bool Retry = false>
    struct Direct {
        uint64_t address;
        uint8_t* host;
        unsigned width;
        bool writable;
        explicit operator uint64_t() const { return address; }
    };
    template<bool Resume, bool Affine = false>
    static auto operand(uint64_t addr, uint8_t* base, unsigned offset, unsigned width, bool writable) {
        if constexpr (Resume) return addr;
        else return Direct<Affine>{addr, base + offset, width, writable};
    }
    // Only the ordinary retry can lack a grant. Do not perform even
    // pointer arithmetic on a failed proof. Keep graph operands non-null.
    template<bool Resume>
    static auto affine_operand(uint64_t addr, uint8_t* base, unsigned offset, unsigned width, bool writable) {
        if constexpr (Resume) return addr;
        else return Direct<true, true>{addr, base ? base + offset : nullptr, width, writable};
    }
    template<bool Write, bool Affine, bool Retry>
    uint8_t* ram(Direct<Affine, Retry> access, unsigned size) const {
        const bool compatible = size == access.width && (!Write || access.writable);
        if constexpr (Retry) {
            if (compatible && !access.host) {
#ifdef PS5_ARM_MEMORY_STATS
                if (data_offsets)
                    return checked(memory.native_stats->affine, size,
                                   [&] { return window<Write>(access.address, size); });
#endif
                return window<Write>(access.address, size);
            }
        }
#ifdef PS5_ARM_WINDOW_REPLAY
        if (replay) ++replay->stats.direct;
#endif
        // The emitter supplies constants here. Even a mismatched lowering
        // cannot widen the grant or turn a read into a write.
        auto* p = compatible ? access.host : nullptr;
#ifndef NDEBUG
        if (p) assert(memory.check_direct(access.address, size, Write) == p);
#endif
#ifdef PS5_ARM_MEMORY_STATS
        ++(p ? memory.native_stats->direct_hits : memory.native_stats->direct_misses);
        if (data_offsets && p) {
            auto& s = *memory.native_stats;
            (Affine ? s.affine : s.stack).payload(size);
            if constexpr (Affine && !Retry) s.proven.payload(size);
        }
#endif
        return p;
    }
#ifdef PS5_ARM_MEMORY_SAMPLE
    // Keep scalar payload instructions in identifiable symbols for PC
    // attribution. A variable-width memcpy can escape to a shared helper.
    PS5_MEMORY_BOUNDARY static uint64_t payload_load(const uint8_t* p, unsigned size) {
        uint64_t value{};
        switch (size) {
        case 1: std::memcpy(&value, p, 1); break;
        case 2: std::memcpy(&value, p, 2); break;
        case 4: std::memcpy(&value, p, 4); break;
        case 8: std::memcpy(&value, p, 8); break;
        default: std::memcpy(&value, p, size);
        }
        return value;
    }
    PS5_MEMORY_BOUNDARY static void payload_store(uint8_t* p, unsigned size, uint64_t value) {
        switch (size) {
        case 1: std::memcpy(p, &value, 1); break;
        case 2: std::memcpy(p, &value, 2); break;
        case 4: std::memcpy(p, &value, 4); break;
        case 8: std::memcpy(p, &value, 8); break;
        default: std::memcpy(p, &value, size);
        }
    }
#endif
    bool read(auto addr, unsigned size, uint64_t& value) const {
        auto* p = ram<false>(addr, size);
        if (!p) return false;
#ifdef PS5_ARM_MEMORY_SAMPLE
        value = payload_load(p, size);
#else
        value = 0;
        std::memcpy(&value, p, size);
#endif
        return true;
    }
    bool write(auto addr, unsigned size, uint64_t value) const {
        auto* p = ram<true>(addr, size);
        if (!p) return false;
#ifdef PS5_ARM_MEMORY_SAMPLE
        payload_store(p, size, value);
#else
        std::memcpy(p, &value, size);
#endif
        return true;
    }
    // read() zero-extended the scalar. The graph owns the sticky dirty bit.
    void publish_scalar(unsigned dst, uint64_t value) {
        const uint64_t lanes[2]{value, 0};
        std::memcpy(xmm + 16 * dst, lanes, sizeof(lanes));
        std::memset(high + 16 * dst, 0, 16);
    }
    // The engine has a single active owner. All YMM banks are resident.
    // Only VEX moves use these helpers. A narrow destination clears YMMH.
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
        // Keep the guest read narrow even at the end of a checked page.
#if defined(__aarch64__)
        static_assert(Width == 4 || Width == 8 || Width == 16);
        uint8x16_t value{};
        std::memcpy(&value, p, Width);
        std::memcpy(v, &value, sizeof(value));
#else
        std::memcpy(v, p, Width);
        if constexpr (Width < 16) std::memset(v + Width, 0, 16 - Width);
#endif
        std::memset(high + 16 * dst, 0, 16);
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
        fp::copy<false>(*this, dst, src);
    }
    uint64_t logic(uint64_t value, unsigned bits) {
        return integer::logic(flags, value, bits);
    }
    uint64_t add(uint64_t a, uint64_t b, unsigned bits, bool sub = false, bool keepCarry = false) {
        return integer::add(flags, a, b, bits, sub, keepCarry);
    }
    bool cond(unsigned cc) const { return integer::cond(flags, cc); }
};
#undef PS5_MEMORY_BOUNDARY
struct Program {
    std::span<const Span> text;
    std::span<const Entry> code;
    std::span<const uint64_t> hints{};
};
#include PS5_ARM_NATIVE_HEADER
#if defined(PS5_ARM_DISPATCH_STATS) && defined(PS5_FEXCORE) && !defined(PS5_ARM_DISPATCH_PLAN)
#error "Regenerate the private ARM header with tools/arm_native.py --dispatch-stats"
#endif
#ifndef PS5_ARM_NATIVE_REGISTRY
static constexpr Program programs[] = {{spans, entries,
#ifdef PS5_ARM_WARM_SITES
    warm_sites
#endif
}};
#endif
static_assert(std::size(programs) > 0);
static_assert([] {
    for (auto& program : programs)
        if (program.text.empty() || program.code.empty() || program.hints.size() > 4096) return false;
    return true;
}());

#if defined(PS5_ARM_FIXED_PAGES) && !defined(PS5_ARM_FIXED_READ_PLAN)
#error "Regenerate the private ARM header with tools/arm_native.py --graph-offsets before using fixed pages"
#elif defined(PS5_ARM_FIXED_PAGES)
// The generated table is shared by all graphs in this program. Resolve
// the slot from the literal at compile time so a guest cannot select it.
template<bool Write, uint64_t Address>
const uint8_t* Machine::ram(PageRead<Address>, unsigned size) const {
    static_assert(!Write);
    constexpr uint64_t offset = Address % 4096, base = Address - offset;
    constexpr size_t slot = std::find(fixed_read_pages.begin(), fixed_read_pages.end(), base)
                          - fixed_read_pages.begin();
    static_assert(fixed_read_pages.size() <= std::tuple_size_v<decltype(page_grants)>);
    if constexpr (slot < fixed_read_pages.size() && Address < (uint64_t{1} << 47)) {
        if ((size == 4 || size == 8) && size <= 4096 - offset) {
            auto& page = page_grants[slot];
            if (!page) page = memory.ordinary_read(base, 4096);
            return page ? page + offset : nullptr;
        }
    }
    return ram<false>(fixed_read(Address), size);
}
#endif

static size_t hash_pc(uint64_t pc) { return (pc * 0x9e3779b97f4a7c15ULL) >> 20; }

Dispatcher::Dispatcher() {
#ifdef PS5_ARM_DATA_OFFSETS
    const auto* preset = std::getenv("PS5_EXPERIMENT_ARM_RUNTIME");
    const auto* option = std::getenv("PS5_EXPERIMENT_ARM_DATA_OFFSETS");
    data_offsets = preset && std::string_view(preset) == "1" &&
                   (!option || std::string_view(option) == "1");
#endif
#ifdef PS5_ARM_TRACE_FRAME
    trace = PrivateTrace::create(PS5_ARM_TRACE_FRAME);
#endif
#ifdef PS5_ARM_WINDOW_REPLAY
    if (WindowReplay::enabled()) replay = std::make_unique<WindowReplay>();
#endif
    // Single-program callers may look up a block before execute validates it.
    if constexpr (std::size(programs) == 1) index(programs[0]);
}

void Dispatcher::index(const Program& program) {
    table.assign(std::bit_ceil(program.code.size() * 2), Entry{});
    for (auto e : program.code) {
        size_t slot = hash_pc(e.pc) & (table.size()-1);
        while (table[slot].run) slot = (slot+1) & (table.size()-1);
        table[slot] = e;
    }
}

Dispatcher::~Dispatcher() = default;

#ifdef PS5_ARM_WINDOW_REPLAY
void Dispatcher::report_windows(uint64_t frame) {
    if (replay) replay->report(frame);
}
#endif

Block Dispatcher::lookup(uint64_t pc) const {
    if (table.empty()) return nullptr;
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
    if (data_offsets) {
        auto report = [&](const char* name, const auto& k) {
            std::fprintf(stderr, "ARM_ACCESS %llu %s %llu %llu %llu %llu %llu\n", frame,
                         name, k.accesses, k.validations, k.refills, k.denials, k.bytes);
        };
        report("stack", s.stack);
        report("fixed", s.fixed);
        report("affine", s.affine);
        report("arbitrary", s.arbitrary);
        std::fprintf(stderr, "ARM_PROVEN %llu %llu %llu %llu %llu\n", frame,
                     s.proven.validations, s.proven.denials, s.proven.accesses, s.proven.bytes);
    }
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
#ifdef PS5_ARM_DISPATCH_STATS
    // Sum every site (including overflow) before either top-N selection.
    uint64_t checked = 0, empty = 0;
    for (const auto& [pc, cost] : top) {
        checked += cost.calls;
        empty += cost.empty;
    }
    std::fprintf(stderr, "ARM_DISPATCH %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
                 frame, links.local, links.tails, links.lookup_hits, links.lookup_misses,
                 dispatch.outer, dispatch.entries, checked, dispatch.retries, empty, dispatch.reference);
    std::fprintf(stderr, "ARM_DISPATCH_TRACE %llu %s\n", frame,
                 dispatch.events.empty() ? "-" : dispatch.events.c_str());
    links.local = links.tails = links.lookup_hits = links.lookup_misses = 0;
    dispatch.outer = dispatch.entries = dispatch.retries = dispatch.reference = 0;
    dispatch.events.clear();
#endif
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

bool Dispatcher::has_warm_sites() {
    return std::ranges::any_of(programs, [](const auto& p) { return !p.hints.empty(); });
}

std::span<const uint64_t> Dispatcher::warm_sites() const {
    return selected ? selected->hints : std::span<const uint64_t>{};
}

static bool matches(const Program& program, FexMemory& memory) {
    for (auto [pc, code] : program.text) {
        if (code.empty()) return false;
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

bool Dispatcher::validate_generation(FexMemory& memory) {
    if (generation != memory.text_epoch()) {
        ++validations;
        const Program* match = nullptr;
        for (const auto& program : programs) {
            if (!matches(program, memory)) continue;
            if (match) {
                match = nullptr; // Never resolve overlapping identities by list order.
                break;
            }
            match = &program;
        }
        if constexpr (std::size(programs) > 1) {
            if (!match) table.clear();
            else if (match != selected) index(*match);
        }
        selected = match;
        generation = memory.text_epoch();
        if (!match) ++rejected;
    }
    return selected != nullptr;
}

uint64_t Dispatcher::execute(Block b, FexMemory& memory, uint64_t* regs, void* xmm, void* high,
                             uint32_t& mxcsr, uint16_t& modified,
                             uint32_t& flags, uint64_t& pc, uint64_t limit, uint64_t stop,
                             uint64_t service, uint8_t& cancel, bool scoped_ss) {
#ifdef PS5_ARM_DISPATCH_STATS
    if (trace_links) exit = b ? "generation" : "unknown";
#endif
    if (!b || !validate_generation(memory)) return 0;
#ifdef PS5_ARM_NATIVE_REGISTRY
    if (b != lookup(pc)) return 0; // Caller may hold a block from a previous generation.
#endif
#ifdef PS5_ARM_MEMORY_STATS
    struct Restore {
        FexMemory& owner;
        FexMemory::NativeStats* previous;
        ~Restore() { owner.native_stats = previous; }
    } restore{memory, memory.native_stats};
    memory.native_stats = &memory_stats;
    if (data_offsets && !arena_probed) {
        memory.probe_arena().report();
        arena_probed = true;
    }
#endif
    Machine m{memory, windows, regs, static_cast<uint8_t*>(xmm), static_cast<uint8_t*>(high),
              mxcsr, pc, limit, stop, service, flags, cancel, scoped_ss};
#ifdef PS5_ARM_DATA_OFFSETS
    m.data_offsets = data_offsets;
#endif
#ifdef PS5_ARM_WINDOW_REPLAY
    if (replay && replay->sample()) m.replay = replay.get();
    // A throwing block or trace must never leave borrowed pointers queued
    // across the dispatch boundary. Normal exits flush the batch below.
    struct PendingReplay {
        WindowReplay* owner;
        ~PendingReplay() { if (owner) owner->reject_pending(); }
    } pending{m.replay};
#endif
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
#ifdef PS5_ARM_DISPATCH_STATS
        if (m.links) ++(b ? links.lookup_hits : links.lookup_misses);
#endif
    } while (b);
#ifdef PS5_ARM_DISPATCH_STATS
    if (m.links) {
        dispatch.entries += limit != m.left;
        if (m.refused) exit = "refused";
        else if (m.pc == stop) exit = "stop";
        else if (m.pc == service) exit = "service";
        else if (!m.left) exit = "budget";
        else if (std::atomic_ref(cancel).load(std::memory_order_relaxed)) exit = "cancel";
        else exit = b ? "guard" : "unknown";
    }
#endif
#ifdef PS5_ARM_TRACE_FRAME
    if (m.trace && m.blocks) m.trace->record(0);
#endif
#ifdef PS5_ARM_WINDOW_REPLAY
    if (m.replay) m.replay->flush(windows, memory);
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
