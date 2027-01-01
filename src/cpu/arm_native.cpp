#ifdef PS5_ARM_CALL_AUDIT
#include "arm_call_audit.hpp"
#endif
#include "arm_native.hpp"
#ifdef PS5_ARM_WARM_MODULES
#include "native_module.hpp"
#endif
#include "native_service_text.hpp"
#ifdef PS5_ARM_WINDOW_REPLAY
#include "arm_window_replay.hpp"
#endif
#include "arm_private_trace.hpp"
#include "guest_integer.hpp"
#include "arm_fp.hpp"
#include "arm_moves.hpp"
#include "arm_masked.hpp"
#include "arm_sse_moves.hpp"
#include "arm_sse_packed.hpp"
#include "arm_sse_scalar.hpp"
#include "arm_mmx.hpp"
#include <algorithm>
#include <mach/mach_time.h>
#include <CommonCrypto/CommonDigest.h>
#include <atomic>
#include <bit>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <span>
#include <stdexcept>
#include <string_view>
#include <tuple>

namespace ps5::cpu::arm_native {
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
    uint64_t fs;
    bool data_offsets{};
    bool direct_memory{};
    uint16_t modified{};
    uint64_t blocks{};

    bool refused{};
    ScalarRun* scalar{};
    X87Bank* x87{};
    bool owned{};
    uint64_t replenished{};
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

#ifdef PS5_ARM_DISPATCH_STATS
    // Count the committed edge at its source. Looking up the destination
    // afterwards can include guard retries and service continuations.
    void transfer(bool linked) {
        if (!links) return;
        if (linked) ++links->tails; // Preserve the unfiltered ARM_DISPATCH total.
        if (pc == stop || pc == service) return;
        if (linked) {
            ++links->transfers.tails; // A compiled head cannot be an INT3.
        } else {
            if (const auto* code = memory.text(pc); code && *code == 0xcc) return;
            ++links->transfers.dynamic;
        }
    }
#endif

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
    using Kind = FexMemory::NativeStats::Kind;
    struct Site {
        Kind kind{Kind::other};
        uint64_t pc{};
        unsigned graph{};
        bool stack_next{};
    };
    mutable Site site{};
    void inventory(Kind kind, uint64_t address, unsigned graph, bool stack_next = false) {
        site = {kind, address, graph, stack_next};
    }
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
    // Refine the same outer query after its timer has stopped. A repeated
    // address is an opportunity only, never authority to reuse a pointer.
    template<bool Write>
    [[gnu::noinline]] uint8_t* dynamic_ram(uint64_t addr, unsigned size) const {
        auto& s = *memory.native_stats;
        const auto fills = s.fills;
        uint8_t* direct{};
        auto* p = checked(s.arbitrary, size, [&] {
            direct = arena<Write>(addr, size);
            return direct ? direct : window<Write>(addr, size);
        });
        auto kind = site.kind;
        if (kind == Kind::first) {
            auto it = s.previous.find(site.pc);
            if (it != s.previous.end())
                kind = it->second == addr ? Kind::object : Kind::changing;
            if (p) s.previous[site.pc] = addr;
        }
        const auto index = static_cast<size_t>(kind);
        auto& grant = s.arena_dynamic[index];
        grant.validations += memory.arena_activity.requested;
        if (direct) {
            grant.payload(size);
            ++s.direct_hits;
            if (site.graph) s.arena_graphs[site.graph][index].payload(size);
        }
        auto& part = s.dynamic[index];
        ++part.validations;
        part.refills += s.fills - fills;
        part.denials += !p;
        if (p) {
            part.payload(size);
            if (site.graph) s.graphs[site.graph][index].payload(size);
        }
        site = site.stack_next ? Site{Kind::stack, site.pc, site.graph} : Site{};
        return p;
    }
#endif
    template<bool Write>
    PS5_MEMORY_BOUNDARY uint8_t* window(uint64_t addr, unsigned size) const {
#ifdef PS5_ARM_WINDOW_REPLAY
        if (replay) return replay->access<Write>(windows, memory, addr, size);
#endif
        return windows.access<Write>(memory, addr, size);
    }
    // The owner publishes rights only for the opt-in, GPU-aware runtime.
    // Never use an immediate grant to construct a persistent window.
    template<bool Write>
    PS5_MEMORY_BOUNDARY uint8_t* arena(uint64_t addr, unsigned size) const {
#ifdef PS5_ARM_WINDOW_REPLAY
        if (replay) return nullptr;
#endif
        return memory.arena_access<Write>(addr, size);
    }
    struct Grant {
        uint64_t start{}, size{};
        uint8_t* host{};
        uint8_t* get(uint64_t addr, unsigned width) const {
            const auto offset = addr - start;
            return width && width <= size && offset <= size - width ? host + offset : nullptr;
        }
    };
    template<bool Write>
    [[gnu::always_inline]] uint8_t* ram(uint64_t addr, unsigned size) const {
#ifdef PS5_ARM_MEMORY_STATS
        if (data_offsets)
            return dynamic_ram<Write>(addr, size);
#else
        if (data_offsets) {
            if (auto* p = arena<Write>(addr, size)) return p;
        }
#endif
        return window<Write>(addr, size);
    }
    template<bool Write, bool Stack = false>
    uint8_t* affine_ram(uint64_t base, int64_t disp, unsigned size) const {
        const uint64_t addr = base + uint64_t(disp);
        auto query = [&]() -> uint8_t* {
            // Preserve guest modulo arithmetic in the checked sequence.
            // A speculative span must not rely on wrapping the anchor.
            if (data_offsets && (disp < 0 ? addr > base : addr < base)) return nullptr;
            auto* p = window<Write>(addr, size);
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
#if defined(PS5_ARM_FIXED_PAGES) || defined(PS5_ARM_MEMORY_STATS)
    // A Machine exists for one owner dispatch. Mutation of permissions,
    // mappings and GPU fences requires a paused engine. Only successful
    // whole-page read grants live here, never a value or a write grant.
    mutable std::array<const uint8_t*, 8> page_grants{};
    template<uint64_t Address, bool Ordinary>
    struct PageRead {
        explicit operator uint64_t() const { return Address; }
    };
    template<bool Write, uint64_t Address, bool Ordinary>
    const uint8_t* ram(PageRead<Address, Ordinary>, unsigned size) const;
#endif
    template<uint64_t Address, bool Ordinary = false>
    static auto fixed_read() {
#ifdef PS5_ARM_FIXED_PAGES
        return PageRead<Address, Ordinary>{};
#else
        if constexpr (!Ordinary) return FixedRead{Address};
#ifdef PS5_ARM_MEMORY_STATS
        else return PageRead<Address, true>{};
#else
        else return Address;
#endif
#endif
    }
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
        if (data_offsets) {
            auto* direct = arena<false>(addr, size);
#ifdef PS5_ARM_MEMORY_STATS
            auto& s = *memory.native_stats;
            s.arena_fixed.validations += memory.arena_activity.requested;
            if (direct) {
                s.arena_fixed.payload(size);
                ++s.direct_hits;
            }
#endif
            if (direct) return direct;
        }
        if ((size != 4 && size != 8) || size > 4096 - addr % 4096) {
#ifdef PS5_ARM_WINDOW_REPLAY
            if (replay) {
                replay->before_excluded<false>(windows, memory, addr, size);
                return windows.access<false>(memory, addr, size);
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
    // The emitted PLT exit has already published the jump and all registers.
    // Nothing below can consume a trap on a refused admission.
    [[gnu::noinline]] void try_service(uint64_t plt, uint64_t slot) {
        if (!scalar || !left || pc == stop || service ||
            scalar->calls.completed >= scalar->calls.max_calls) return;
        stack[0] = stack[1] = {};
#if defined(PS5_ARM_FIXED_PAGES) || defined(PS5_ARM_MEMORY_STATS)
        page_grants.fill(nullptr);
#endif
        depth = 0;
        const auto rsp = r[4];
        if (!scalar->invoke(*scalar, plt, slot, pc, rsp, xmm)) return;
        modified |= 1;
        // The helper has run. Publish the exact pending C3 if the live
        // return check failed. Never fall back to the INT3 in that case.
        if (scalar->calls.pending_ret) {
            refuse(pc + 1, left);
            return;
        }
        r[4] += 8;
        pc = scalar->target;
        ++scalar->calls.completed;
        // Scoped execution reserves the final poll and spends the first
        // charge of the new slice on C3. Neither INT3 nor C3 is native work.
        const auto next = scalar->quantum - bool(scalar->calls.scoped);
        replenished += next - left;
        scalar->closed += scalar->quantum - left + 1;
        left = next;
    }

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
    PS5_MEMORY_BOUNDARY uint8_t* stack_ram(uint64_t addr, unsigned size, [[maybe_unused]] unsigned uses = 0) {
#ifdef PS5_ARM_MEMORY_STATS
        if (data_offsets) {
            auto& counts = BP ? memory.native_stats->bp : memory.native_stats->sp;
            if (!uses) ++counts.probes;
            else if (uses == 1) ++counts.single;
            else ++counts.grouped;
            return checked(memory.native_stats->stack, 0, [&] { return stack_lookup<Write, BP>(addr, size); });
        }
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
        if (data_offsets && p) assert(memory.check_direct(access.address, size, Write) == p);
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
    // Keep the width even when Clang outlines a checked access. Fixed-size
    // copies also support unaligned operands. Sampling isolates just the copy.
    template<unsigned Width>
    PS5_MEMORY_BOUNDARY static uint64_t payload_load(const uint8_t* p) {
        static_assert(Width == 1 || Width == 2 || Width == 4 || Width == 8);
        uint64_t value{};
        std::memcpy(&value, p, Width);
        return value;
    }
    template<unsigned Width>
    PS5_MEMORY_BOUNDARY static void payload_store(uint8_t* p, uint64_t value) {
        static_assert(Width == 1 || Width == 2 || Width == 4 || Width == 8);
        std::memcpy(p, &value, Width);
    }
    template<unsigned Width>
    bool read(auto addr, uint64_t& value) const {
        auto* p = ram<false>(addr, Width);
        if (!p) return false;
        value = payload_load<Width>(p);
        return true;
    }
    template<unsigned Width>
    bool write(auto addr, uint64_t value) const {
        auto* p = ram<true>(addr, Width);
        if (!p) return false;
        payload_store<Width>(p, value);
        return true;
    }
    // read() zero-extended the scalar. The graph owns the sticky dirty bit.
    void publish_scalar(unsigned dst, uint64_t value) {
        const uint64_t lanes[2]{value, 0};
        std::memcpy(xmm + 16 * dst, lanes, sizeof(lanes));
        std::memset(high + 16 * dst, 0, 16);
    }
    // Only VMOVSS/SD loads and scalar or low-half stores reach here.
    template<unsigned Width, bool Full = true>
    bool load_vec(auto addr, unsigned dst) {
        return load_vec<Width, Full>(modified, addr, dst);
    }
    template<unsigned Width, bool Full = true>
    bool load_vec(uint16_t& dirty, auto addr, unsigned dst) {
        static_assert(Width == 4 || Width == 8);
        uint64_t value;
        if (!read<Width>(addr, value)) return false;
        if constexpr (Full) {
            publish_scalar(dst, value);
            dirty |= 1u << dst;
        } else {
            // An earlier successful scalar load already dirtied this register
            // and cleared bits 255:64. Always replace 63:32, even for VMOVSS.
            std::memcpy(xmm + 16 * dst, &value, sizeof(value));
        }
        return true;
    }
    template<unsigned Width>
    bool store_vec(auto addr, unsigned src) const {
        static_assert(Width == 4 || Width == 8);
        return write<Width>(addr, fp::lane<Width>(*this, src, 0));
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
#include PS5_ARM_NATIVE_HEADER
#if defined(PS5_ARM_OWNER_GRAPHS) && PS5_ARM_OWNER_GRAPHS != 2
#error "Regenerate this private ARM program with tools/arm_native.py for single-graph execution"
#endif
#if defined(PS5_ARM_DISPATCH_STATS) && defined(PS5_FEXCORE) && !defined(PS5_ARM_DISPATCH_PLAN)
#error "Regenerate the private ARM header with tools/arm_native.py --dispatch-stats"
#endif
#ifndef PS5_ARM_IMAGE_UNIT
#ifndef PS5_ARM_NATIVE_REGISTRY
static constexpr Program programs[] = {{spans, entries,
#ifdef PS5_ARM_WARM_SITES
    warm_sites,
#else
    {},
#endif
#ifdef PS5_ARM_PAGE_BRIDGES
    bridge_spans, bridge_entries,
#else
    {}, {},
#endif
#ifdef PS5_ARM_OWNER_GRAPHS
#if !defined(PS5_ARM_IMAGE_RANGE) || !defined(PS5_ARM_PROGRAM_ABI) || !defined(PS5_ARM_GENERATOR_VERSION) || !defined(PS5_ARM_IMAGE_SHA256)
#error "Regenerate the combined ARM program with tools/arm_native.py for image ownership"
#endif
    owner_descriptor(PS5_ARM_PROGRAM_ABI, PS5_ARM_GENERATOR_VERSION, PS5_ARM_IMAGE_RANGE, PS5_ARM_IMAGE_SHA256)
#ifdef PS5_ARM_LIBRARY_IMAGES
    , {}, library_images
#elif defined(PS5_ARM_CALLBACKS)
    , {}, {}
#endif
#ifdef PS5_ARM_CALLBACKS
    , callbacks
#endif
#elif defined(PS5_ARM_DATA_OFFSETS)
    {.ownership=Ownership::standalone}
#endif
}};
#endif
#ifdef PS5_ARM_STATIC_UNBOUND
static_assert(std::size(programs) == 0);
#elif defined(PS5_ARM_WARM_MODULES)
static_assert(std::size(bindings) > 0 && std::size(programs) == 0);
#else
static_assert(std::size(programs) > 0);
static_assert([] {
    for (auto& program : programs)
        if (program.text.empty() || program.code.empty() || program.hints.size() > 4096) return false;
    return true;
}());
#endif
#endif // PS5_ARM_IMAGE_UNIT

#if defined(PS5_ARM_FIXED_PAGES) && !defined(PS5_ARM_FIXED_READ_PLAN)
#error "Regenerate the private ARM header with tools/arm_native.py --graph-offsets before using fixed pages"
#elif defined(PS5_ARM_FIXED_PAGES) || defined(PS5_ARM_MEMORY_STATS)
// The generated table is shared by all graphs in this program. Resolve
// the slot from the literal at compile time so a guest cannot select it.
template<bool Write, uint64_t Address, bool Ordinary>
const uint8_t* Machine::ram(PageRead<Address, Ordinary>, unsigned size) const {
    static_assert(!Write);
#ifdef PS5_ARM_FIXED_READ_PLAN
    constexpr uint64_t offset = Address % 4096, base = Address - offset;
    constexpr size_t slot = std::find(fixed_read_pages.begin(), fixed_read_pages.end(), base)
                          - fixed_read_pages.begin();
    static_assert(fixed_read_pages.size() <= std::tuple_size_v<decltype(page_grants)>);
    if constexpr (slot < fixed_read_pages.size() && Address < (uint64_t{1} << 47)) {
        if ((!Ordinary || direct_memory) && (size == 4 || size == 8) && size <= 4096 - offset) {
            auto& page = page_grants[slot];
#ifdef PS5_ARM_MEMORY_STATS
            auto& s = *memory.native_stats;
            if (!page) {
                ++s.pages.validations;
                page = checked(s.fixed, 0, [&] { return memory.ordinary_read(base, 4096); });
                s.pages.denials += !page;
            }
            if (page) {
                s.pages.payload(size);
                s.fixed.payload(size);
                ++s.direct_hits;
                site = {};
            }
#else
            if (!page) page = memory.ordinary_read(base, 4096);
#endif
            if (page) {
                assert(memory.check_direct(Address, size, false) == page + offset);
                return page + offset;
            }
            if constexpr (!Ordinary) return nullptr;
        }
    }
#endif
    if constexpr (Ordinary) return ram<false>(Address, size);
    else return ram<false>(fixed_read(Address), size);
}
#endif

#ifndef PS5_ARM_IMAGE_UNIT
static size_t hash_pc(uint64_t pc) { return (pc * 0x9e3779b97f4a7c15ULL) >> 20; }

std::span<const Program> Dispatcher::linked_programs() { return programs; }

Dispatcher::Dispatcher() {
#ifdef PS5_ARM_WARM_MODULES
    const auto* cold = std::getenv("PS5_EXPERIMENT_ARM_COLD");
    resolve_module = cold && std::string_view(cold) == "1";
#endif
    bind(linked_programs());
}

Dispatcher::Dispatcher(std::shared_ptr<const Program> program) : pin(std::move(program)) {
    // Only built-in fixtures may use partial diagnostic images.
    if (pin && pin->descriptor.ownership == Ownership::owner) bind({pin.get(), 1});
}

void Dispatcher::bind(std::span<const Program> available) {
    // Descriptor and entry ownership are immutable for the entire lease.
    // Only executable contents and access rights vary with the text epoch.
    for (const auto& program : available)
        if (program.compatible()) candidates.push_back(&program);
    const auto* option = std::getenv("PS5_EXPERIMENT_ARM_DATA_OFFSETS");
    data_offsets = pin || only_owner_programs() || !option || std::string_view(option) == "1";
    const auto* direct = std::getenv("PS5_EXPERIMENT_ARM_DIRECT_MEMORY");
    direct_memory = data_offsets && (!direct || std::string_view(direct) == "1");
#ifdef PS5_ARM_TRACE_FRAME
    trace = PrivateTrace::create(PS5_ARM_TRACE_FRAME);
#endif
#ifdef PS5_ARM_WINDOW_REPLAY
    if (WindowReplay::enabled()) replay = std::make_unique<WindowReplay>();
#endif
    // Single-program callers may look up a block before execute validates it.
    if constexpr (std::size(programs) == 1) {
        if (!pin && !candidates.empty()) index(programs[0]);
    }
}

bool Dispatcher::index(const Program& program) {
    table.assign(std::bit_ceil(program.code.size() * 2), Entry{});
    for (auto e : program.code) {
        size_t slot = hash_pc(e.pc) & (table.size()-1);
        while (table[slot].run) {
            if (table[slot].pc == e.pc) {
                table.clear();
                return false;
            }
            slot = (slot+1) & (table.size()-1);
        }
        table[slot] = e;
    }
    return true;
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
    if (data_offsets && arena_probed) {
        auto report = [&](const char* name, const auto& k) {
            std::fprintf(stderr, "ARM_ACCESS %llu %s %llu %llu %llu %llu %llu\n", frame,
                         name, k.accesses, k.validations, k.refills, k.denials, k.bytes);
        };
        report("stack", s.stack);
        report("fixed", s.fixed);
        report("affine", s.affine);
        report("arbitrary", s.arbitrary);
        if (direct_memory)
            std::fprintf(stderr, "ARM_FIXED %llu %llu %llu %llu %llu\n", frame,
                         s.pages.validations, s.pages.denials, s.pages.accesses, s.pages.bytes);
        constexpr const char* kinds[]{"indexed", "replacing", "fixed", "stack",
                                      "object", "changing", "first", "other"};
        static_assert(std::size(kinds) == static_cast<size_t>(Machine::Kind::count));
        auto arena = [&](const char* name, const auto& part) {
            std::fprintf(stderr, "ARM_ARENA_ACCESS %llu %s %llu %llu %llu\n", frame, name,
                         part.validations, part.accesses, part.bytes);
        };
        arena("literal", s.arena_fixed);
        for (size_t j = 0; j < std::size(kinds); ++j) {
            arena(kinds[j], s.arena_dynamic[j]);
            for (const auto& [graph, counts] : s.arena_graphs)
                if (counts[j].accesses)
                    std::fprintf(stderr, "ARM_ARENA_GRAPH %llu %u %s %llu %llu\n", frame, graph,
                                 kinds[j], counts[j].accesses, counts[j].bytes);
            const auto& k = s.dynamic[j];
            std::fprintf(stderr, "ARM_DYNAMIC %llu %s %llu %llu %llu %llu %llu\n", frame,
                         kinds[j], k.accesses, k.validations, k.refills, k.denials, k.bytes);
            for (const auto& [graph, counts] : s.graphs)
                if (counts[j].accesses)
                    std::fprintf(stderr, "ARM_GRAPH_ACCESS %llu %u %s %llu %llu\n", frame, graph,
                                 kinds[j], counts[j].accesses, counts[j].bytes);
        }
        std::fprintf(stderr, "ARM_STACK_CHECKS %llu %llu %llu %llu %llu %llu %llu\n", frame,
                     s.sp.single, s.sp.grouped, s.sp.probes, s.bp.single, s.bp.grouped, s.bp.probes);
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
    auto& t = links.transfers;
    std::fprintf(stderr, "ARM_TRANSFERS %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
                 frame, t.graph_local, t.fused_local, t.tails, t.dynamic, t.budget, t.refusals,
                 t.graph_entries, t.graph_charges, t.resume_steps);
    t = {};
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

bool Dispatcher::only_owner_programs() {
    // The launcher chooses defaults before it knows which image will match.
    return std::ranges::all_of(programs, [](const auto& p) { return p.descriptor.ownership == Ownership::owner; });
}

std::span<const uint64_t> Dispatcher::warm_sites() const {
    return selected ? selected->hints : std::span<const uint64_t>{};
}

bool Program::compatible() const {
    // Linked functions already have final host addresses. Reject unbound
    // relocations rather than trusting an artifact to select a host PC.
#if defined(__aarch64__) && defined(__ARM_NEON)
    constexpr auto host = ProgramDescriptor::arm64 | ProgramDescriptor::neon;
#else
    constexpr uint64_t host = 0;
#endif
    if (!descriptor.compatible(host) || !relocations.empty() || text.empty() ||
        code.empty() || hints.size() > 4096) return false;
    // The loader bounds the dependency graph to 127 libraries. Local
    // module order need not be address order.
    if (libraries.size() > 127 || ((!libraries.empty() || !callbacks.empty()) &&
            descriptor.ownership != Ownership::owner))
        return false;
    for (size_t i = 0; i < libraries.size(); ++i) {
        const auto& image = libraries[i];
        if (!valid_text_range(image.base, image.size)) return false;
        auto overlaps = [&](const Image& other) {
            return image.base < other.base + other.size && other.base < image.base + image.size;
        };
        if (overlaps(descriptor.image) || std::ranges::any_of(libraries.first(i), overlaps)) return false;
    }
    for (size_t i = 0; i < callbacks.size(); ++i) {
        using Kind = Callback::Kind;
        const auto& c = callbacks[i];
        auto key = [](const Callback& row) { return std::tie(row.image, row.offset, row.kind); };
        if (c.image > libraries.size() || c.kind > Kind::thread_create ||
            (i && key(callbacks[i-1]) >= key(c))) return false;
        const auto& image = c.image ? libraries[c.image-1] : descriptor.image;
        if (c.offset >= image.size) return false;
        if (c.entry != Callback::no_entry &&
            (c.entry >= code.size() || code[c.entry].pc != image.base + c.offset || !code[c.entry].run))
            return false;
        if (c.unsigned_key && ((c.kind != Kind::qsort && c.kind != Kind::bsearch) ||
                              (c.unsigned_key != 2 && c.unsigned_key != 4))) return false;
    }
    auto covered = [](std::span<const Span> spans, std::span<const Entry> entries) {
        uint64_t end = 0;
        for (const auto& [pc, bytes] : spans) {
            if (!pc || pc < end || pc >= (1ULL << 47) || bytes.empty() ||
                bytes.size() > (1ULL << 47) - pc) return false;
            end = pc + bytes.size();
        }
        for (const auto& [pc, run] : entries) {
            auto it = std::ranges::upper_bound(spans, pc, {}, &Span::pc);
            if (!run || it == spans.begin()) return false;
            --it;
            if (pc - it->pc >= it->bytes.size()) return false;
        }
        return true;
    };
    for (size_t i = 1; i < bridges.size(); ++i)
        if (bridges[i-1].pc >= bridges[i].pc) return false;
    return covered(text, code) && covered(bridge_text, bridges);
}

bool Program::matches(std::span<const Span> required, FexMemory& memory) const {
    for (auto [pc, code] : required) {
        if (descriptor.ownership == Ownership::owner) {
            auto contains = [&](const Image& image) {
                const auto offset = pc - image.base;
                return pc >= image.base && offset < image.size && code.size() <= image.size - offset;
            };
            if (!contains(descriptor.image) && !std::ranges::any_of(libraries, contains)) return false;
        }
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

// https://github.com/coma8765/gta5-port-macos/blob/master/docs/architecture/STATIC_COMPILATION_ARCHITECTURE.md#runtime-admission
bool Dispatcher::validate_generation(FexMemory& memory) {
    if (generation != memory.text_epoch()) {
        owner_generation = 0;
        windows = {};
        ++validations;
#ifdef PS5_ARM_WARM_MODULES
        // Resolve only against the immutable loaded image. Revalidation
        // after publication may only resume this session's original pin.
        if (!pin && resolve_module) {
            auto result = module::resolve(memory, bindings);
            if (result.program && index(*result.program)) {
                pin = std::move(result.program);
                candidates.push_back(pin.get());
                selected = pin.get();
            }
            generation = memory.text_epoch();
            if (!selected) ++rejected;
            result.report(selected != nullptr);
            return selected != nullptr;
        }
#endif
        const Program* match = nullptr;
        for (const auto* program : candidates) {
            if (!program->matches(program->text, memory)) continue;
            const auto& descriptor = program->descriptor;
            if (descriptor.ownership == Ownership::owner) {
                // Each complete file-backed range must be a single immutable
                // allocation, including bytes in uncompiled gaps.
                auto verified = [&](const Image& image) {
                    if (!memory.immutable(image.base, image.size)) return false;
                    std::array<uint8_t, CC_SHA256_DIGEST_LENGTH> digest{};
                    CC_SHA256(memory.text(image.base), static_cast<CC_LONG>(image.size), digest.data());
                    return digest == image.sha256;
                };
                if (!verified(descriptor.image) || !std::ranges::all_of(program->libraries, verified)) continue;
            }
            if (match) {
                match = nullptr; // Never resolve overlapping identities by list order.
                break;
            }
            match = program;
        }
        if (!match) table.clear();
        else if ((table.empty() || (selected && match != selected)) && !index(*match)) match = nullptr;
        selected = match;
        generation = memory.text_epoch();
        if (!match) ++rejected;
    }
    return selected != nullptr;
}

CallbackProof Dispatcher::callback(const FexMemory& memory, CallbackTarget target) const {
    using Status = CallbackProof::Status;
    if (!admitted || admitted->descriptor.ownership != Ownership::owner) return {};
    // Only normal owner admission can renew the digest and bridge checks.
    if (selected != admitted || !owner_generation || owner_generation != memory.text_epoch())
        return {Status::stale};

    auto matches = [&](const Image& image) {
        return image.base == target.base && image.size == target.size;
    };
    uint16_t image = 0;
    if (!matches(admitted->descriptor.image)) {
        auto libraries = admitted->libraries;
        auto it = std::ranges::find_if(libraries, matches);
        if (it == libraries.end()) return {Status::wrong_image};
        image = 1 + (it - libraries.begin());
    }
    const auto offset = target.pc - target.base;
    if (offset >= target.size) return {Status::wrong_image};
    auto rows = admitted->callbacks;
    auto it = std::ranges::lower_bound(rows, std::pair{image, uint32_t(offset)}, {},
        [](const Callback& c) { return std::pair{c.image, c.offset}; });
    bool found = false;
    for (; it != rows.end() && it->image == image && it->offset == offset; ++it) {
        found = true;
        if (it->kind != target.kind) continue;
        if (it->unsigned_key) return {Status::proven, it->unsigned_key};
        return {Status::unsupported};
    }
    return {found ? Status::wrong_abi : Status::absent};
}

bool Dispatcher::admit(FexMemory& memory) {
    if (owner_generation == memory.text_epoch()) return true;
    // A changed registry selection needs its own bounded startup. Only
    // the originally admitted image may resume after a mapping change.
    if (!validate_generation(memory) || (admitted && selected != admitted) ||
        !selected->matches(selected->bridge_text, memory)) return false;
    admitted = selected;
    owner_generation = generation;
    return true;
}

Block Dispatcher::owned_lookup(uint64_t pc) const {
    auto block = lookup(pc);
    // The generator bounds each straight-line prefix to 64 instructions. The
    // extra table is never consulted before independent image validation.
    if (block || (pc & 4095) <= 4096 - 64 * 15 || !owner_generation) return block;
    const auto entries = selected->bridges;
    const auto it = std::ranges::lower_bound(entries, pc, {}, &Entry::pc);
    return it != entries.end() && it->pc == pc ? it->run : nullptr;
}

Exit Dispatcher::run(Bank& bank, FexMemory& memory, uint64_t stop, uint64_t service,
                     uint8_t& cancel, bool gpu_pending, bool scoped_ss, void* opaque, Step step,
                     ScalarRun* scalar, X87Bank* x87) {
    bool checked = false;
    for (;;) {
        if (owner_generation != memory.text_epoch()) return Exit::invalidated;
        const auto* code = bank.pc ? memory.text(bank.pc) : nullptr;
        if (!code) return Exit::fetch;
        if (bank.pc == stop || bank.pc == service) return Exit::stop;
        if (!bank.left) return Exit::yield;
        if (std::atomic_ref(cancel).load(std::memory_order_relaxed)) return Exit::cancelled;
        if (gpu_pending && !memory.has_gpu_fences()) return Exit::fence;
        if (*code == 0xcc) {
            ++bank.pc;
            --bank.left;
            return Exit::service;
        }
        const auto start = trace_links ? mach_absolute_time() : 0;
        ++probes;
        uint64_t retired{};
        const auto b = owned_lookup(bank.pc);
        // Stop before executing the target. A hit need not retire.
        if (transitions.enabled) {
            if (transitions.returning) {
                transitions.service = transitions.return_service;
                transitions.finish(b ? Transitions::reentry : Transitions::miss, start);
                transitions.returning = transitions.service = false;
            }
            transitions.service = transitions.service && *code == 0xc3;
        }
        if (b) {
            uint16_t modified{};
            uint32_t status = bank.fp_enabled ? bank.mxcsr : 0;
            const auto closed = scalar ? scalar->closed : 0;
            const auto completed = scalar ? scalar->calls.completed : 0;
            // owned_lookup above resolved this exact PC in the live epoch.
            retired = execute_resolved(b, memory, bank.gpr, bank.lo, bank.hi, status, modified,
                                       bank.flags, bank.pc, bank.left, stop, service, cancel, scoped_ss, true, scalar, x87,
                                       bank.tls);
            if (bank.fp_enabled) bank.mxcsr = status;
            bank.dirty |= modified;
            if (scalar) {
                // DT-init charges RET in a separate dispatch. Scoped
                // execution pays both the trap and RET here.
                bank.left += scalar->closed - closed;
                bank.left -= (scalar->calls.completed - completed) * (scalar->calls.scoped ? 2 : 1);
            }
            bank.left -= retired;
        }
        if (trace_links) {
            ticks += mach_absolute_time() - start;
            if (retired && checked) {
                ++progress.reentries;
                checked = false;
            }
        }
#ifdef PS5_ARM_DISPATCH_STATS
        if (retired && trace_links) dispatch.record('A');
#endif
        if (scalar && scalar->calls.pending_ret) {
            --bank.left; // The INT3 committed, but RIP still points at C3.
            return Exit::stop;
        }
        if (retired) {
            if (transitions.enabled) transitions.service = false;
            continue;
        }
        // A cancelled block can refuse without progress. Do not charge
        // that instruction or treat cancellation as unsupported execution.
        if (std::atomic_ref(cancel).load(std::memory_order_relaxed)) return Exit::cancelled;
        // Even a zero-progress check can retire a fence or invalidate
        // the conditions under which this service offer was made.
        scalar = nullptr;
        if (trace_links) ++(b ? progress.zero : progress.missing);
#ifdef PS5_ARM_CHECKED_AUDIT
        if (audit) std::fprintf(stderr, "ARM_AUDIT P %llu %s\n", bank.pc,
                                !b ? "missing" : lookup(bank.pc) ? "ordinary" : "bridge");
#endif
        const auto left = bank.left;
        if (!step(opaque, bank)) return Exit::unsupported;
        if (trace_links && bank.left < left) {
            if (transitions.enabled) transitions.resume();
            ++progress.steps;
            checked = true;
        }
    }
}

uint64_t Dispatcher::execute(Block b, FexMemory& memory, uint64_t* regs, void* xmm, void* high,
                             uint32_t& mxcsr, uint16_t& modified,
                             uint32_t& flags, uint64_t& pc, uint64_t limit, uint64_t stop,
                             uint64_t service, uint8_t& cancel, bool scoped_ss, bool owned, ScalarRun* scalar, X87Bank* x87,
                             uint64_t fs) {
#ifdef PS5_ARM_DISPATCH_STATS
    if (trace_links) exit = b ? "generation" : "unknown";
#endif
    if (!b || !validate_generation(memory)) return 0;
    // A finite call or a rejected owner admission also uses the shared
    // ordinary blocks. Preserve their original refusal and retry policy.
    if (owned && owner_generation != generation) return 0;
    // An externally resolved entry may belong to another program.
    if ((pin || std::size(programs) > 1) && b != (owned ? owned_lookup(pc) : lookup(pc))) return 0;
    return execute_resolved(b, memory, regs, xmm, high, mxcsr, modified, flags, pc,
                            limit, stop, service, cancel, scoped_ss, owned, scalar, x87, fs);
}

uint64_t Dispatcher::execute_resolved(Block b, FexMemory& memory, uint64_t* regs, void* xmm, void* high,
                                      uint32_t& mxcsr, uint16_t& modified, uint32_t& flags, uint64_t& pc,
                                      uint64_t limit, uint64_t stop, uint64_t service,
                                      uint8_t& cancel, bool scoped_ss, bool owned, ScalarRun* scalar, X87Bank* x87,
                                      uint64_t fs) {
    const auto ownership = selected->descriptor.ownership;
    const bool use_offsets = data_offsets && (ownership == Ownership::standalone ||
                                              (owned && ownership == Ownership::owner));
#ifdef PS5_ARM_MEMORY_STATS
    struct Restore {
        FexMemory& owner;
        FexMemory::NativeStats* previous;
        ~Restore() { owner.native_stats = previous; }
    } restore{memory, memory.native_stats};
    memory.native_stats = &memory_stats;
    if (use_offsets && !arena_probed) {
        memory.probe_arena().report();
        arena_probed = true;
    }
#endif
    Machine m{memory, windows, regs, static_cast<uint8_t*>(xmm), static_cast<uint8_t*>(high),
              mxcsr, pc, limit, stop, service, flags, cancel, scoped_ss, fs};
    m.scalar = scalar;
    m.x87 = x87;
    m.owned = owned;
    m.data_offsets = use_offsets;
    m.direct_memory = direct_memory && use_offsets && owned && ownership == Ownership::owner;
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
        const auto before = m.left - m.replenished;
        b(m);
        if (before == m.left - m.replenished || !m.left || m.refused) break;
        // Dynamic returns are resolved inside native dispatch. Direct edges
        // are compulsory tail calls, including backward branches.
        b = owned ? owned_lookup(m.pc) : lookup(m.pc);
#ifdef PS5_ARM_DISPATCH_STATS
        if (m.links) ++(b ? links.lookup_hits : links.lookup_misses);
#endif
    } while (b);
    const auto retired = limit + m.replenished - m.left;
    // A dynamic lookup can fail after a productive prefix. Its target
    // may hit a boundary before the next probe ever requests a step.
    if (owned && m.links) {
        progress.dynamic_misses += !b;
        progress.refusals += m.refused;
    }
#ifdef PS5_ARM_DISPATCH_STATS
    if (m.links) {
        dispatch.entries += retired != 0;
        if (scalar && scalar->calls.pending_ret) exit = "stop";
        else if (m.refused) { ++links.transfers.refusals; exit = "refused"; }
        else if (m.pc == stop) exit = "stop";
        else if (m.pc == service) exit = "service";
        else if (!m.left) { ++links.transfers.budget; exit = "budget"; }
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
#ifdef PS5_ARM_CHECKED_AUDIT
    // A productive prefix can still refuse at an interior instruction.
    if (audit) std::fprintf(stderr, "ARM_AUDIT N %llu %llu %llu %s\n", pc, m.pc, retired,
                            m.refused ? "refused" : !b ? "dynamic" : "boundary");
#endif
    if (x87 && !x87->publish()) throw std::runtime_error("arm_native_x87_write");
    pc = m.pc;
    flags = m.flags;
    modified = m.modified;
    mxcsr = m.mxcsr;
#ifdef PS5_ARM_MEMORY_STATS
    memory_stats.charges += retired;
#endif
    charges += retired;
    entries += retired != 0;
    return retired;
}
#endif // PS5_ARM_IMAGE_UNIT
}
