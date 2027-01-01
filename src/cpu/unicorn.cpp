#ifdef PS5_ARM_CALL_AUDIT
#include "arm_call_audit.hpp"
#endif
#include "reference.hpp"
#include "native_session.hpp"
#include "prt_detach.hpp"
#include "uma_reads.hpp"
#include "gpu_lease.hpp"
#include "fex_operand.hpp"
#ifdef PS5_ARM_CAPTURE_REFRESH
#include "arm_capture_refresh.hpp"
#endif
#include "../checkpoint/archive.hpp"
#include <cstring>
#ifdef PS5_FEXCORE
#include "fex_memory.hpp"
#if defined(__aarch64__) && defined(__ARM_NEON)
#include "zero_snapshot.hpp"
#include <arm_neon.h>
#endif
#include "fexcore.hpp"
#if defined(PS5_ARM_NATIVE_HEADER) || defined(PS5_ARM_COLD_OWNER)
#define PS5_ARM_OWNER 1
#include "arm_native.hpp"
#include "native_threads.hpp"
#include "native_service_text.hpp"
#include "arm_host_spans.hpp"
#include <climits>
#endif
#endif
#include "vex.hpp"
#include "aes_rounds.hpp"
#include "forward_copy.hpp"
#include "complement_copy.hpp"
#include "native_blocks.hpp"
#include "paeth.hpp"
#include "vector.hpp"
#include <unicorn/unicorn.h>
#if __has_include(<unicorn/x86-checked-guard.h>)
#include <unicorn/x86-checked-guard.h>
#define PS5_NATIVE_CHECKED_GUARD 1
#endif

#if __has_include(<unicorn/x86-checked-ret.h>)
#include <unicorn/x86-checked-ret.h>
#define PS5_NATIVE_CHECKED_RET 1
#endif

#if (defined(PS5_ARM_SERVICE_RESUME) || defined(PS5_ARM_COLD_OWNER)) && defined(PS5_NATIVE_CHECKED_RET) && !defined(PS5_FEX_REPLAY) && !defined(PS5_ARM_TRACE_FRAME) && !defined(PS5_ARM_WINDOW_REPLAY)
#define PS5_NATIVE_COMPILED_SERVICES 1
#endif

#if __has_include(<unicorn/x86-resident-dispatch.h>)
#include <unicorn/x86-resident-dispatch.h>
#define PS5_NATIVE_RESIDENT_DISPATCH 1
#if defined(PS5_NATIVE_COMPILED_SERVICES) && defined(PS5_ARM_NATIVE_HEADER)
#define PS5_NATIVE_SCOPED_RET 1
#endif
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cinttypes>
#include <cmath>
#include <cstdlib>
#include <iterator>
#include <map>
#include <sys/sysctl.h>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace ps5::cpu {
namespace arm_native { struct ScalarRun; }
#ifdef PS5_TEST_DEADLINE_POLLS
thread_local unsigned deadline_polls{}, round_batches{}, fill_batches{}, complement_batches{};
thread_local uint32_t observed_flags{};
#endif
namespace {
using Clock = std::chrono::steady_clock;
using Context = std::unique_ptr<uc_context, decltype(&uc_context_free)>;

void check(uc_err status) {
    if (status != UC_ERR_OK) throw std::runtime_error(uc_strerror(status));
}

class CheckedEngine;

class CheckedMemory final : public GuestMemory {
    friend class CheckedEngine;
    Engine& engine;
    bool emulating{};
    void observe_operand(uint64_t address, uint64_t size);
    // Values 0 and 1 retain the existing one-byte checkpoint encoding.
    enum GpuAccess : uint8_t { gpu_none, gpu_match_cpu, gpu_read_only, gpu_only };
    struct Mapping {
        uint64_t start;
        unsigned flags;
        GpuAccess gpu{};
        // Borrowed from FexMemory only while this entire mapping has
        // no Unicorn view. Always null for guard pages and CPU data.
        uint8_t* device{};

        // Restore a split as RW data, then replay read-only protections.
        bool checkpoint_split_data(uint64_t end) const {
            return !device && (start | end) % 16384 == 0 &&
                   ((flags == 6 && gpu == gpu_none) || (flags == 4 && gpu == gpu_match_cpu));
        }
    };
    // Conservative envelope to avoid extra lookups for ordinary accesses.
    uint64_t device_begin{UINT64_MAX}, device_end{};
    // Keyed by exclusive end. Unicorn rejects overlapping mappings.
    std::map<uint64_t, Mapping> mappings;
    // Unbacked texture pages are absent from both CPU backends. The AMM
    // service owns this table and reinstalls it after checkpoint restore.
    std::vector<PrtRange> prt;
    uint64_t immutable_end{};
    // Engine-local, direct-mapped instruction bytes. Keep tags contiguous
    // so invalidating every slot never touches the 64 KiB of text.
    static constexpr size_t page_size = 4096, slots = 16;
    std::array<uint64_t, slots> text_bases;
    using Pages = std::array<std::array<uint8_t, page_size>, slots>;
    Pages text_pages;
    std::unique_ptr<Pages> plain;

#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
    CheckedEngine* host_spans{};
    CopyResult prepare_guest_store(uint64_t address, size_t size) const;
    mutable HostSpanStats span_stats;
    // One ordinary and one GPU-visible data mapping, both by value. These
    // certify permissions only. Actual accesses still synchronize and look
    // up the current backing, including after a callback on another owner.
    struct Grant {
        Mapping mapping{};
        uint64_t end{};
        bool covers(uint64_t address, uint64_t stop, unsigned permission) const {
            return mapping.start <= address && stop <= end && (mapping.flags & permission);
        }
    };
    mutable Grant cpu_grant, gpu_grant;
    // Only "pages" allocates this second level. Hash the first requested
    // page, including high bits for large strides. A collision is harmless:
    // the full original interval and permissions must still match.
    using GrantPages = std::array<Grant, 512>;
    std::unique_ptr<GrantPages> span_pages;
    static size_t grant_slot(uint64_t address) {
        return ((address / page_size) * 0x9e3779b97f4a7c15ULL) >> 55;
    }

    // Call only with a checked, nonempty interval. All grants contain
    // whole-page data, so a write hit proves exactly flags 6.
    const Grant* data_grant(uint64_t address, uint64_t end, unsigned permission) const {
        if (cpu_grant.covers(address, end, permission)) return &cpu_grant;
        if (gpu_grant.covers(address, end, permission)) return &gpu_grant;
        if (!span_pages) return nullptr;
        const auto& page = (*span_pages)[grant_slot(address)];
        if (!page.covers(address, end, permission)) return nullptr;
        auto& recent = page.mapping.gpu ? gpu_grant : cpu_grant;
        recent = page;
        return &recent;
    }
    void clear_grants() {
        cpu_grant = {};
        gpu_grant = {};
        if (span_pages) span_pages->fill({});
    }
    void remember(uint64_t address, uint64_t stop, const Mapping& mapping) const {
        if (stop % page_size || (mapping.flags != 4 && mapping.flags != 6)) return;
        const Grant grant{mapping, stop};
        (mapping.gpu ? gpu_grant : cpu_grant) = grant;
        if (span_pages) (*span_pages)[grant_slot(address)] = grant;
    }
#endif

    CopyResult validate(uint64_t address, size_t size, unsigned permission) const {
        if (size > UINT64_MAX - address) return CopyResult::overflow;
        const auto end = address + size;
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
        const bool data = size && (permission == 4 || permission == 2);
        if (data) {
            span_stats.probe(false);
            if (host_spans && data_grant(address, end, permission)) {
                span_stats.hit(false);
                return CopyResult::ok;
            }
        }
#endif
        const auto first = mappings.upper_bound(address);
        for (auto it = first; address < end; ++it) {
            if (it == mappings.end() || it->second.start > address) return CopyResult::unmapped;
            if (!(it->second.flags & permission)) return CopyResult::protected_access;
            address = it->first;
        }
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
        if (host_spans && data && end <= first->first) remember(end - size, first->first, first->second);
#endif
        return CopyResult::ok;
    }

public:
    explicit CheckedMemory(Engine& owner) : engine(owner) { invalidate_text(); }

    // No aligned page can have this tag. Bytes are used only after a full read.
    void invalidate_text() { text_bases.fill(UINT64_MAX); }

    // Most writes from emulated vector instructions target a single data
    // page. Such a write cannot affect any cached immutable code page.
    void invalidate_write(uint64_t address, size_t size) {
        if (size > page_size - address % page_size) return invalidate_text();
        auto& tag = text_bases[(address / page_size) % slots];
        if (tag == address - address % page_size) tag = UINT64_MAX;
    }

    // Exclude executable pages and partial mappings with tail hooks.
    bool ordinary_data(uint64_t address, size_t size, bool writable) const {
        const auto it = mappings.upper_bound(address);
        return it != mappings.end() && it->first % page_size == 0 &&
               it->second.start <= address && size <= it->first - address &&
               (it->second.flags == 6 || (!writable && it->second.flags == 4));
    }

#if defined(PS5_NATIVE_CHECKED_RET) || defined(PS5_ARM_OWNER)
    bool immutable_exec_range(uint64_t pc, uint64_t bytes) const {
        const auto it = mappings.upper_bound(pc);
        return it != mappings.end() && it->second.start <= pc &&
               bytes <= it->first - pc && (it->second.flags & 3) == 1;
    }
#endif

    const uint8_t* cached_text(uint64_t pc) const {
        const auto slot = (pc / page_size) % slots;
        return text_bases[slot] == (pc & ~uint64_t{page_size - 1})
            ? text_pages[slot].data() + pc % page_size : nullptr;
    }

    void enable_decision_cache() {
        if (!plain) plain = std::make_unique<Pages>();
    }

    // Only valid alongside a successful cached_text lookup. Refilling a
    // text slot clears its decisions, including after a host code rewrite.
    uint8_t& decision(uint64_t pc) {
        return (*plain)[(pc / page_size) % slots][pc % page_size];
    }

    // Only whole executable pages without guest write permission qualify.
    const uint8_t* immutable_text(uc_engine* uc, uint64_t pc) {
        const auto base = pc & ~uint64_t{page_size - 1};
        const auto slot = (pc / page_size) % slots;
        auto& bytes = text_pages[slot];
        auto& tag = text_bases[slot];
        if (base != tag) {
            const auto it = mappings.upper_bound(base);
            if (it == mappings.end() || it->second.start > base || it->first - base < bytes.size() ||
                (it->second.flags & 3) != 1)
                return nullptr;
            // Invalidate the victim first in case the backend reads only a prefix.
            tag = UINT64_MAX;
            if (uc_mem_read(uc, base, bytes.data(), bytes.size()) != UC_ERR_OK) return nullptr;
            if (plain) (*plain)[slot].fill(0);
            tag = base;
        }
        return bytes.data() + (pc - base);
    }

    bool overlaps_immutable_code(uint64_t address, size_t size) const {
        if (address >= immutable_end) return false;
        for (auto it = mappings.upper_bound(address); it != mappings.end(); ++it) {
            if (it->second.start > address && it->second.start - address >= size) break;
            if ((it->second.flags & 3) == 1) return true;
        }
        return false;
    }

    void record(uint64_t address, uint64_t size, unsigned flags, auto install) {
        // Allocate bookkeeping before handing a pointer to Unicorn. Nothing
        // after a successful install may throw and strand a backend mapping.
        auto [entry, added] = mappings.emplace(address + size, Mapping{address, flags});
        if (!added) throw std::runtime_error("overlapping_guest_mapping");
        try {
            install();
        } catch (...) {
            mappings.erase(entry);
            throw;
        }
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
        clear_grants();
#endif
        if ((flags & 3) == 1) immutable_end = std::max(immutable_end, address + size);
        invalidate_text();
    }

    void record(uint64_t address, uint64_t size, unsigned flags) {
        record(address, size, flags, [] {});
    }

    auto next_prt(uint64_t address) const {
        return std::upper_bound(prt.begin(), prt.end(), address, [](uint64_t pos, const PrtRange& r) {
            return pos < r.address + r.size;
        });
    }

    static bool gpu_allowed(const Mapping& mapping, bool writable) {
        return writable ? mapping.gpu == gpu_only || (mapping.gpu == gpu_match_cpu && mapping.flags == 6)
                        : mapping.gpu != gpu_none;
    }

    // A newly backed page takes precedence while a paused AMM transaction
    // replaces an old sparse interval. Never bridge a real permission gap.
    bool walk_gpu(uint64_t address, uint64_t end, bool writable, auto it, auto visit) const {
        while (address < end) {
            const bool backed = it != mappings.end() && it->second.start <= address;
            auto stop = end;
            if (backed) {
                if (!gpu_allowed(it->second, writable))
                    return false;
                stop = std::min(stop, it->first);
                ++it;
            } else {
                if (writable || prt.empty()) return false;
                const auto hole = next_prt(address);
                if (hole == prt.end() || hole->address > address) return false;
                stop = std::min(stop, hole->address + hole->size);
                if (it != mappings.end()) stop = std::min(stop, it->second.start);
            }
            visit(address, stop - address, backed);
            address = stop;
        }
        return true;
    }

    bool gpu_readable(uint64_t address, uint64_t size, bool writable = false) const {
#ifdef PS5_ARM_CAPTURE_REFRESH
        CaptureRefresh::Leaf refresh(CaptureRefresh::visibility);
#endif
        if (!size || size > UINT64_MAX - address) return false;
        const auto end = address + size;
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
        span_stats.probe(true);
        if (host_spans && gpu_grant.covers(address, end, 4) &&
            gpu_allowed(gpu_grant.mapping, writable)) {
            span_stats.hit(true);
            return true;
        }
        // A previously successful ordinary mapping check also proves GPU
        // visibility and writability, even for a CPU-only or read-only span.
        // Never remember a failed lookup, a hole or a composite interval.
        if (span_pages) {
            if (const auto* grant = data_grant(address, end, 4)) {
                const bool allowed = gpu_allowed(grant->mapping, writable);
                span_stats.hit(true);
                if (!allowed) span_stats.denied();
                return allowed;
            }
        }
#endif
        const auto first = mappings.upper_bound(address);
        if (!walk_gpu(address, end, writable, first, [](uint64_t, uint64_t, bool) {})) return false;
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
        // Sparse reads may succeed with no backing or across several records.
        if (host_spans && first != mappings.end() && first->second.start <= address && end <= first->first)
            remember(address, first->first, first->second);
#endif
        return true;
    }

    bool device_page(uint64_t address) const {
        if (address < device_begin || address >= device_end) return false;
        const auto it = mappings.upper_bound(address);
        return it != mappings.end() && it->second.start <= address && it->second.device;
    }

    // Privileged access only, after synchronization. A span may include
    // ordinary pages and multiple adjacent independent device allocations.
    template<bool write>
    void transfer(uc_engine* uc, uint64_t address, auto* data, size_t bytes) const {
        auto ordinary = [&](size_t n) {
            if constexpr (write) check(uc_mem_write(uc,address,data,n));
            else check(uc_mem_read(uc,address,data,n));
            address += n;
            data += n;
        };
        if (bytes > UINT64_MAX-address) throw std::invalid_argument("invalid_memory_range");
        const auto end = address+bytes;
        if (address < device_end && end > device_begin) {
            for (auto it = mappings.upper_bound(address); it != mappings.end() && it->second.start < end; ++it) {
                const auto& m = it->second;
                if (!m.device) continue;
                if (address < m.start) ordinary(m.start-address);
                const auto n = std::min(end,it->first)-address;
                auto* ptr = m.device+(address-m.start);
                if constexpr (write) std::memmove(ptr,data,n);
                else std::memmove(data,ptr,n);
                address += n;
                data += n;
            }
        }
        if (address != end) ordinary(end-address);
    }

    bool read_prt(uc_engine* uc, uint64_t address, std::span<uint8_t> bytes) const {
        if (prt.empty() || address >= prt.back().address + prt.back().size ||
            bytes.size() > UINT64_MAX - address || address + bytes.size() <= prt.front().address) return false;
        const auto first = next_prt(address);
        if (first == prt.end() || first->address >= address + bytes.size() ||
            !gpu_readable(address, bytes.size())) return false;
        return walk_gpu(address, address + bytes.size(), false, mappings.upper_bound(address),
                        [&](uint64_t pos, uint64_t size, bool backed) {
            auto* dst = bytes.data() + (pos - address);
            if (backed) transfer<false>(uc,pos,dst,size);
            else std::memset(dst, 0, size);
        });
    }

    void protect_data(uc_engine* uc, uint64_t address, uint64_t size, unsigned flags, GpuAccess gpu) {
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
        // GPU rights may change even when CPU permissions are unchanged.
        clear_grants();
#endif
        invalidate_text();
        constexpr uint64_t page = 16 * 1024;
        auto data = [](unsigned f) { return f == 4 || f == 6; };
        if ((gpu == gpu_only ? flags != 0 : !data(flags)) || !size ||
            size > UINT64_MAX - address || (address | size) % page)
            throw std::invalid_argument("invalid_data_protection");
        const auto end = address + size;
        const auto first = mappings.upper_bound(address);
        auto last = first;
        for (auto cursor = address; cursor < end; ++last) {
            // A partial tail cannot participate even if Unicorn backs it
            // with an entire physical page. Exclude guard and code pages.
            if (last == mappings.end() || last->second.start > cursor ||
                last->first % 4096 || (!data(last->second.flags) && last->second.gpu != gpu_only))
                throw std::invalid_argument("invalid_data_range");
            cursor = last->first;
        }

        // A protection change can split or join intervals. Attach the
        // complete affected allocations first, still with zero CPU rights.
        // Failure leaves any already attached pages equally inaccessible.
        for (auto it = first; it != last; ++it) {
            auto& m = it->second;
            if (!m.device) continue;
            check(uc_mem_map_ptr(uc,m.start,it->first-m.start,UC_PROT_NONE,m.device));
            m.device = nullptr;
        }

        // Allocate all replacement nodes before changing backend permissions.
        // Preserve the original CPU and GPU state of the two outer fragments.
        decltype(mappings) replacement;
        if (first->second.start < address) replacement.emplace(address, first->second);
        replacement.emplace(end, Mapping{address, flags, gpu});
        const auto tail = std::prev(last);
        if (tail->first > end)
            replacement.emplace(tail->first, Mapping{end, tail->second.flags, tail->second.gpu});

        auto protect = [&](auto it, unsigned f) {
            const auto begin = std::max(address, it->second.start);
            const auto length = std::min(end, it->first) - begin;
            return uc_mem_protect(uc, begin, length, !f ? UC_PROT_NONE : f == 4 ? UC_PROT_READ : UC_PROT_READ | UC_PROT_WRITE);
        };
        for (auto it = first; it != last; ++it) {
            if (it->second.flags == flags) continue;
            const auto status = protect(it, flags);
            if (status != UC_ERR_OK) {
                // A previous operation may have joined several Unicorn
                // regions in one checked record. Restore that record too.
                for (auto undo = first; undo != std::next(it); ++undo)
                    if (undo->second.flags != flags) check(protect(undo, undo->second.flags));
                check(status);
            }
        }
        mappings.erase(first, last);
        mappings.merge(replacement);
    }

    // The tag certifies a whole nonwritable text page. Crossing its end
    // always falls back to the ordinary access path.
    bool read_cached_text(uint64_t address, std::span<uint8_t> bytes) const {
        const auto offset = address % page_size;
        const auto slot = (address / page_size) % slots;
        if (bytes.size() > page_size - offset || text_bases[slot] != address - offset) return false;
        std::copy_n(text_pages[slot].data() + offset, bytes.size(), bytes.data());
        return true;
    }

    // Fetch instruction bytes from executable mappings, including execute-only
    // guest text. Data operands still go through read() and write().
    CopyResult fetch(uint64_t address, std::span<uint8_t> bytes) {
        if (read_cached_text(address, bytes)) return CopyResult::ok;
        auto result = validate(address, bytes.size(), 1);
        if (result == CopyResult::ok) engine.read(address, bytes);
        return result;
    }

    CopyResult read(uint64_t address, std::span<uint8_t> bytes) override {
#ifdef PS5_ARM_CAPTURE_REFRESH
        CaptureRefresh::Leaf refresh(CaptureRefresh::read, bytes.size());
#endif
        auto result = validate(address, bytes.size(), 4);
        if (result == CopyResult::ok) {
            engine.read(address, bytes);
            if (emulating) observe_operand(address, bytes.size());
        }
        return result;
    }

    CopyResult probe_read(uint64_t address, size_t size) const { return validate(address, size, 4); }
    CopyResult probe_write(uint64_t address, size_t size) const { return validate(address, size, 2); }

#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
    bool publish_masked_store(uint64_t address, size_t length, unsigned stride, auto enabled) const;
#endif

    void synchronize_fill(uint64_t address, size_t size);

    CopyResult fill(uint64_t address, uint8_t byte, size_t size) override {
        if (!size) return CopyResult::ok;
        if (const auto status = probe_write(address, size); status != CopyResult::ok) return status;
        // Check the entire fill before changing even its first chunk.
        synchronize_fill(address, size);
        if (const auto status = probe_write(address, size); status != CopyResult::ok) return status;
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
        if (host_spans) {
            const auto status = prepare_guest_store(address, size);
            if (status != CopyResult::ok) return status;
        }
#endif
        std::array<uint8_t, 16384> block;
        block.fill(byte);
        while (size) {
            const auto chunk = std::min(size, block.size());
            engine.write(address, std::span(block).first(chunk));
            address += chunk;
            size -= chunk;
        }
        return CopyResult::ok;
    }

#ifdef PS5_FEXCORE
    std::optional<bool> compare_snapshot(uint64_t, std::span<const uint8_t>) override;
    std::optional<size_t> scan_zero(uint64_t address, size_t limit) override;
#endif
    CopyResult write(uint64_t address, std::span<const uint8_t> bytes) override;
};

#ifdef PS5_NATIVE_CHECKED_GUARD
using CheckedInstructionState = uc_x86_checked_guard;
#else
struct CheckedInstructionState {
    uint64_t remaining, instruction_pc, checkpoint, service_stop, saved_start;
    uint8_t cancelled, started;
};
#endif

// One owner runs and mutates the engine. Only cancel() may be called concurrently.
class CheckedEngine : public Engine, private CheckedInstructionState {
    friend class CheckedMemory;
#ifdef PS5_FEX_REPLAY
    friend class FexReplay;
#endif
    std::unique_ptr<uc_engine, decltype(&uc_close)> engine{nullptr, uc_close};
    CheckedMemory checked{*this};
#ifdef PS5_FEXCORE
    FexMemory* shared_memory{};
protected:
    bool checked_gpu_pages{};
#ifdef PS5_ARM_OWNER
    bool use_hosts{}, require_admission{}, admitted{}, preparation_started{};
#ifdef PS5_ARM_NATIVE_FIXTURE
    bool worker_fences{};
#else
    static constexpr bool worker_fences = true;
#endif
    arm_native::Worker* fence_host{};
#ifdef PS5_ARM_WORKER_SHADOW
    bool shadow_enabled{};
    arm_native::WorkerBank* worker_bank{};
    arm_native::WorkerShadowStats shadow_stats{};
#endif
#ifdef PS5_ARM_SERVICE_PROBE
    uint64_t service_mutations{};
#endif
    uint64_t checked_deadline_reads{}, checked_deadline_bypasses{};
#ifdef PS5_ARM_SERVICE_RESUME
    FexExecutor::Controls offered_controls{}, checked_controls{};
    void clear_controls() { offered_controls = checked_controls = {}; }
#endif
#ifdef PS5_ARM_NATIVE_READ_STATS
    uint64_t text_reads{}, deferred_text_reads{}, backend_reads{};
#endif
#endif
    FexExecutor* executor{};
    FexExecutor* lazy{};
    bool reenter{}, mixed_loop{}, single_fallback{}, time_fallback{true};
    uint64_t fallback_start{}, reentry_pc{};
    std::array<uint64_t, 16> recent_exits{};
    unsigned exits_seen{};
    uint64_t unspent() const { return remaining; }
private:
#endif
    Context initial{nullptr, uc_context_free};
    struct Thread {
        Context saved;
        uint64_t service_stop{};
        bool at_service{};
#ifdef PS5_ARM_NATIVE_HEADER
        uint64_t resumed_service{};
#ifdef PS5_NATIVE_SCOPED_RET
        uint64_t service_epoch{}, service_rsp{}, caller{};
        bool owner_pending{};
#endif
#endif
#ifdef PS5_ARM_WORKER_SHADOW
        bool shadow_valid{};
#endif
    };
    std::vector<Thread> threads;
    // While resident, the engine owns this thread's registers. All other
    // threads own their saved context, and the allocation survives switches.
    uc_context* resident{};
    bool resident_dispatch{};
    bool executing{};
    bool scoped_vdivss{};
#ifdef PS5_NATIVE_CHECKED_RET
    const bool ret_diagnostics = [] {
        const char* value = std::getenv("PS5_RET_DIAGNOSTICS");
        return value && std::string_view(value) == "1";
    }();
    std::map<std::string_view, uint64_t> ret_declines;
    std::nullopt_t decline_ret(std::string_view why) {
        if (ret_diagnostics) ++ret_declines[why];
        return std::nullopt;
    }
#endif
    std::unique_ptr<rosetta::Worker> worker;
    bool batch_complement_copy{};
    std::unique_ptr<native_blocks::Cache> blocks;
    std::vector<GpuWriteRange> fenced;
    std::unique_ptr<UmaReads> uma_reads;
    std::shared_ptr<const GpuVersion> retained;
    // Only guest helpers that emulate an instruction use CheckedMemory
    // for its operands. Ordinary Unicorn loads already have a memory hook.
    struct Emulation {
        CheckedMemory& memory;
        explicit Emulation(CheckedMemory& m) : memory(m) { memory.emulating = true; }
        ~Emulation() { memory.emulating = false; }
    };
    std::function<void()> retire;
    std::exception_ptr gpu_failure;
    std::optional<GpuWriteRange> ticket;
    std::optional<uint64_t> prior_ticket;
    bool ticket_rewritten{};
    unsigned retirement_depth{};

    bool pending_access(uint64_t address, uint64_t size, bool write = false) const {
        if (!retire || !size) return false;
        // Coalesced half-open intervals have strictly increasing ends.
        // Find the first end beyond this access's start, without adding
        // size to a possibly untrusted address.
        if (address >= fenced.back().address + fenced.back().size) return false;
        auto it = std::partition_point(fenced.begin(), fenced.end(), [address](const auto& range) {
            return range.address + range.size <= address;
        });
        // A crossing load can reach a writer beyond the first reader.
        for (; it != fenced.end() && (it->address <= address || it->address - address < size); ++it)
            if (write || !it->read_only) return true;
        return false;
    }

    void synchronize(uint64_t address, uint64_t size, bool write, bool guest) {
        while (gpu_failure || pending_access(address, size, write))
            join_gpu(guest ? (write ? "guest_write" : "guest_read")
                           : (write ? "host_write" : "host_read"));
    }

    Clock::time_point deadline;
    std::optional<uint64_t> fault_address;
    Reason reason{};
    const char* detail = "";


    Context snapshot() {
        uc_context* raw{};
        check(uc_context_alloc(engine.get(), &raw));
        Context context(raw, uc_context_free);
        check(uc_context_save(engine.get(), raw));
        return context;
    }

    void spill_resident() {
        if (!resident) return;
#ifdef PS5_ARM_SERVICE_RESUME
        clear_controls();
#endif
#ifdef PS5_FEXCORE
        if (lazy) lazy->materialize(engine.get());
#endif
        check(uc_context_save(engine.get(), resident));
        resident = nullptr;
    }

    void load_context(uc_context* context) {
        if (resident == context) return;
        spill_resident();
        check(uc_context_restore(engine.get(), context));
        if (resident_dispatch) resident = context;
    }

    void read_register(uc_context* context, int reg, void* value) const {
#ifdef PS5_FEXCORE
        if (lazy && resident == context && reg != UC_X86_REG_RIP && reg != UC_X86_REG_RSP) {
#ifdef PS5_ARM_NATIVE_HEADER
            if (lazy->read_pending_xmm(reg, value)) return;
#endif
            lazy->materialize(engine.get());
        }
#endif
        check(resident == context ? uc_reg_read(engine.get(), reg, value)
                                  : uc_context_reg_read(context, reg, value));
    }

    void write_register(uc_context* context, int reg, const void* value) {
#ifdef PS5_ARM_SERVICE_RESUME
        if (reg == UC_X86_REG_RIP || reg == UC_X86_REG_EFLAGS || reg == UC_X86_REG_MXCSR ||
            reg == UC_X86_REG_RSP) clear_controls();
#endif
#ifdef PS5_FEXCORE
        if (lazy && resident == context && reg != UC_X86_REG_RIP) {
            if (reg == UC_X86_REG_RAX || reg == UC_X86_REG_R11) {
                uint64_t bits;
                std::memcpy(&bits, value, sizeof(bits));
                if (lazy->write_pending(reg, bits)) return;
            }
#ifdef PS5_ARM_NATIVE_HEADER
            if (lazy->write_pending_xmm(reg, value)) return;
#endif
            lazy->materialize(engine.get());
        }
#endif
        check(resident == context ? uc_reg_write(engine.get(), reg, value)
                                  : uc_context_reg_write(context, reg, value));
    }

    // Only diagnostic history. Never use this to authorize a RET or clear
    // Unicorn's private exception state. A service may follow many native
    // dispatches without a single intervening Unicorn resume.
#ifdef PS5_NATIVE_CHECKED_RET
    uc_err last_resume{UC_ERR_OK};
#endif
    uc_err resume_execution(std::optional<uint64_t> retry_pc) {
        const auto status = resume_unicorn(retry_pc);
#ifdef PS5_FEXCORE
        if (executor) executor->after_reference_resume(status == UC_ERR_INSN_INVALID);
#endif
#ifdef PS5_NATIVE_CHECKED_RET
        if (ret_diagnostics) last_resume = status;
#endif
        return status;
    }

    uc_err resume_unicorn(std::optional<uint64_t> retry_pc) {
#ifdef PS5_NATIVE_RESIDENT_DISPATCH
        // Invalid-instruction recovery has already committed the next RIP.
        if (resident) return uc_x86_resume_resident_dispatch(engine.get());
#endif
        if (retry_pc) return uc_emu_start(engine.get(), *retry_pc, UINT64_MAX, 0, 0);
        uint64_t pc{};
        check(uc_reg_read(engine.get(), UC_X86_REG_RIP, &pc));
        return uc_emu_start(engine.get(), pc, UINT64_MAX, 0, 0);
    }

    void halt(Reason why, const char* message = "") {
        reason = why;
        detail = message;
        uc_emu_stop(engine.get());
    }

    // The caller can explicitly omit the wall limit for native execution.
    // Re-evaluate it for each request, including a checked service return.
    bool deadline_expired(Clock::time_point limit) {
#ifdef PS5_ARM_OWNER
        if (use_hosts) {
            if (limit == Clock::time_point::max()) {
                checked_deadline_bypasses += time_fallback;
                return false;
            }
            checked_deadline_reads += time_fallback;
        }
#endif
        return Clock::now() >= limit;
    }

    bool deadline_expired() {
#ifdef PS5_TEST_DEADLINE_POLLS
        ++deadline_polls;
#endif
        return deadline_expired(deadline);
    }

    // A new stop can lie inside a block cached on an earlier dispatch.
    // Unicorn's translation-time end address alone misses those stops.
    bool at_stop(uint64_t pc) const {
        return pc && (pc == checkpoint || pc == service_stop);
    }
    enum class Correction { none, vex, rounds, paeth, fill, copy, complement };

    // REX + C7 + ModRM + SIB + disp32 + imm32. A byte store cannot
    // split. A possible prefix at the page edge needs a complete fetch.
    static constexpr unsigned store_max_size = 12;
    static bool possible_store(const uint8_t* op, size_t available) {
        if (!op) return true;
        unsigned i = op[0] == 0x66;
        if (i < available && (op[i] & 0xf0) == 0x40) ++i;
        return i >= available || op[i] == 0xc7;
    }

    // Unicorn may commit the mapped bytes before reporting a fault on
    // the next page. Only intercept a denied suffix. Valid stores keep
    // the ordinary TCG path, including GPU callbacks and watches.
    [[gnu::noinline]] static bool split_store_fault(uc_engine* uc, CheckedEngine& self,
                                                   uint64_t pc, uint32_t size, const uint8_t* op) {
        std::array<uint8_t,store_max_size> copy;
        if (!op || size > 4096 - pc%4096) {
            if (self.checked.fetch(pc,std::span(copy).first(size)) != CopyResult::ok) return false;
            op = copy.data();
        }
        const auto m = decode_store_imm({op,size});
        if (m.length != size || m.width == 1) return false;
        constexpr int regs[]{UC_X86_REG_RAX, UC_X86_REG_RCX, UC_X86_REG_RDX, UC_X86_REG_RBX,
                             UC_X86_REG_RSP, UC_X86_REG_RBP, UC_X86_REG_RSI, UC_X86_REG_RDI,
                             UC_X86_REG_R8, UC_X86_REG_R9, UC_X86_REG_R10, UC_X86_REG_R11,
                             UC_X86_REG_R12, UC_X86_REG_R13, UC_X86_REG_R14, UC_X86_REG_R15};
        uint64_t values[16]{};
        for (unsigned reg : {m.base,m.index})
            if (reg != FexOperand::none) check(uc_reg_read(uc,regs[reg],&values[reg]));
        const auto address = m.address(values,pc);
        const auto first = 4096 - address%4096;
        if (first >= m.width || self.checked.probe_write(address,first) != CopyResult::ok) return false;
        const auto denied = address + first;
        const auto status = self.checked.probe_write(denied,m.width-first);
        if (status == CopyResult::ok) return false;
        const bool protected_page = status == CopyResult::protected_access || self.checked.device_page(denied);
        const auto fault = self.tail_fault({0,denied,protected_page ? "write_protected" : "write_unmapped"});
        self.fault_address = fault.fault;
        self.halt(Reason::fault,fault.detail);
        return true;
    }

#ifdef PS5_NATIVE_CHECKED_GUARD
#ifdef UC_X86_CHECKED_REGISTER_REUSE
    // Translation-time filter for the sole code hook. These forms cannot
    // trigger execute_instruction's substitutions, even on a deadline poll.
    // TCG separately checks the final IR for helpers, exits and side effects
    // before it defers any PC or budget store across an instruction.
    static bool register_instruction(const uint8_t* bytes, size_t size, bool spans) {
        if (size < 2) return false;
        const bool rex = (bytes[0] & 0xf0) == 0x40;
        const auto* op = bytes + rex;
        const auto length = size - rex;
        if (length < 2) return false;
        const bool direct = op[1] >= 0xc0;
        switch (op[0]) {
        case 0x01: case 0x03: case 0x09: case 0x0b:
        case 0x21: case 0x23: case 0x29: case 0x2b:
        case 0x31: case 0x33: case 0x39: case 0x3b:
        case 0x85: case 0x89: case 0x8b:
            return length == 2 && direct;
        }
        if (!spans) return false;
        const auto group = (op[1] >> 3) & 7;
        switch (op[0]) {
        case 0x81: case 0x83: // ADD, OR, AND, SUB, XOR, CMP
            return direct && group != 2 && group != 3 && length == (op[0] == 0x81 ? 6u : 3u);
        case 0x05: case 0x0d: case 0x25: case 0x2d:
        case 0x35: case 0x3d: case 0xa9: // accumulator, imm32
            return length == 5;
        case 0xc7: case 0xf7: // MOV or TEST r/m, imm32
            return direct && group == 0 && length == 6;
        case 0x8d: {
            // LEA computes an address without accessing it. No segment
            // or address-size prefixes are admitted, only an optional REX.
            if (direct) return false;
            const bool sib = (op[1] & 7) == 4;
            if (sib && length < 3) return false;
            const auto base = op[1 + sib] & 7;
            const auto mod = op[1] >> 6;
            const unsigned displacement = mod == 1 ? 1 : (mod == 2 || base == 5 ? 4 : 0);
            return length == 2u + sib + displacement;
        }
        default: // MOV r32/64, imm32/64
            return (op[0] & 0xf8) == 0xb8 && length == (rex && (bytes[0] & 8) ? 9u : 5u);
        }
    }
#endif

    // Keep this conservative alongside correct_vex(), vector_step(), and
    // bmi_step(). Only classify opcodes after Unicorn decoded their full
    // prefix, opcode and ModRM. Operand-level rejections still use the hook.
    static bool vex_may_need_hook(const uint8_t* op, size_t size) {
        const bool vex3 = op[0] == 0xc4;
        const size_t prefix = vex3 ? 3 : 2;
        if (size < prefix + 2) return true;
        const auto opcode = op[prefix];
        if (vex3 && opcode == 0xf7) return true; // BMI2
        const unsigned map = vex3 ? op[1] & 31 : 1;
        switch (map) {
        case 1:
            switch (opcode) {
            case 0x2c: return (op[prefix - 1] & 3) == 3; // VCVTTSD2SI
            case 0x2d: return (op[prefix - 1] & 3) >= 2; // VCVTSS2SI, VCVTSD2SI
            case 0x2f: return (op[prefix - 1] & 3) == 0; // VCOMISS
            case 0x14: case 0x15: return (op[prefix - 1] & 3) <= 1; // VUNPCKL/HPS, VUNPCKL/HPD
            case 0x6c: case 0x6d: return (op[prefix - 1] & 3) == 1; // VPUNPCKL/HQDQ
            case 0x60: case 0x61: case 0x68: case 0x69: // VPUNPCKL/HBW, VPUNPCKL/HWD
            case 0x6a: case 0xf6: return (op[prefix - 1] & 3) == 1; // VPUNPCKHDQ / VPSADBW
            case 0x51: return (op[prefix - 1] & 3) != 2; // VSQRTPS/PD/SD
            case 0x52: case 0x53: return !(op[prefix - 1] & 1); // VRSQRT and VRCP, PS/SS
            case 0xd0: return op[prefix - 1] & 1; // VADDSUBPS/PD
            case 0xda: case 0xde: case 0xea: case 0xee: return (op[prefix - 1] & 3) == 1; // VPMIN/MAXUB/SW
            case 0xd5: case 0xd8: case 0xd9: case 0xdc: // VPMULLW, VPSUBUSB/W, VPADDUSB
            case 0xe0: case 0xe3: // VPAVGB/W
            case 0xf8: case 0xf9: case 0xfb: return (op[prefix - 1] & 3) == 1; // VPSUBB/W/Q
            case 0xe7: return (op[prefix - 1] & 3) == 1; // VMOVNTDQ
            case 0x2b: // VMOVNTPS/PD
            case 0x54: case 0x55: case 0x56:
                return (op[prefix - 1] & 3) <= 1; // VAND, VANDN and VOR PS/PD
            case 0xe6: return (op[prefix - 1] & 3) == 1 || (op[prefix - 1] & 3) == 2;
            case 0xc4: case 0xe4: case 0xe5: case 0xf5: // VPINSRW, VPMULH[U]W, VPMADDWD
            case 0xd1: case 0xd3: case 0xe1: case 0xe2: case 0xf1: case 0xf3: // Shared shifts
                return (op[prefix - 1] & 3) == 1;
            case 0x5a: return (op[prefix - 1] & 3) <= 2; // VCVTPS2PD / VCVTPD2PS / VCVTSS2SD
            case 0x5c:
                if ((op[prefix - 1] & 7) == 3) return true; // VSUBSD
                if ((op[prefix - 1] & 3) <= 1) return true; // VSUBPS/PD XMM/YMM
                if ((op[prefix - 1] & 7) == 2) return true; // VSUBSS
                [[fallthrough]];
            case 0x5b:
                return (op[prefix - 1] & 4) != 0 || (op[prefix - 1] & 3) == 2 ||
                       (!(op[prefix - 1] & 3) && op[prefix + 1] < 0xc0); // VCVTDQ2PS m128
            case 0x5d: case 0x5f: case 0xc2: // Scoped VMIN/MAX and VCMP
                return true;
            case 0x58: case 0x59:
                if ((op[prefix - 1] & 7) == 2) return true; // VADDSS/VMULSS including VEX3
                if ((op[prefix - 1] & 3) <= 1) return true; // VADDPS/PD, VMULPS/PD XMM/YMM
                if ((op[prefix - 1] & 7) == 3) return true; // VADDSD/VMULSD
                [[fallthrough]];
            case 0x5e:
                if ((op[prefix - 1] & 3) <= 1) return true; // VDIVPS/PD XMM/YMM
                return (op[prefix - 1] & 7) == 3 || (op[prefix - 1] & 7) == 2; // VDIVSD/SS
            case 0x10: case 0x11: case 0x12: case 0x13: case 0x16: case 0x17: case 0x28: case 0x29:
            case 0x50: case 0x57: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66: case 0x67: case 0x6b: case 0x6e: case 0x6f: case 0x70:
            case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77: case 0x7c: case 0x7d:
            case 0x7e: case 0x7f: case 0xc5: case 0xc6: case 0xd2: case 0xf2: case 0xd4: case 0xd6: case 0xd7: case 0xdb: case 0xdf:
            case 0xeb: case 0xef: case 0xf4: case 0xfa: case 0xfc: case 0xfd: case 0xfe:
                return true;
            default:
                return false;
            }
        case 2:
            switch (opcode) {
            case 0xf3: return !(op[2] & 3) && (op[4] & 0x38) == 0x18; // BLSI r/m
            case 0xf5: return !(op[2] & 3); // BZHI
            case 0xdb: case 0xdc: case 0xdd: case 0xde: case 0xdf: return (op[2] & 3) == 1; // VAES
            case 0x1c: case 0x1d: case 0x1e: case 0x41: // VPABSB/W/D, VPHMINPOSUW
            case 0x28: return (op[2] & 3) == 1; // VPMULDQ
            case 0x2c: case 0x2d: case 0x2e: case 0x2f: // VMASKMOVPS/PD
            case 0x8c: case 0x8e: return (op[2] & 3) == 1; // VPMASKMOVD/Q
            case 0x00: case 0x0c: case 0x0d: case 0x0e: case 0x0f: case 0x13: case 0x16: case 0x17: case 0x18: case 0x19: case 0x1a: case 0x29: case 0x2a: case 0x2b:
            case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x25:
            case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35:
            case 0x01: case 0x02: case 0x06: // VPHADDW/D, VPHSUBD
            case 0x04: case 0x08: case 0x40: // VPMADDUBSW, VPSIGNB, VPMULLD
            case 0x38: case 0x39: case 0x3a: case 0x3b: case 0x3c: case 0x3d: case 0x3e: case 0x3f:
            case 0x36: case 0x37: case 0x45: case 0x46: case 0x47: case 0x58: case 0x59: case 0x5a: case 0x78: case 0x79:
                return true;
            default:
                return is_fma3_opcode(opcode);
            }
        case 3:
            if (opcode == 0x44 || opcode == 0xdf) return (op[2] & 3) == 1; // VPCLMULQDQ / VAESKEYGENASSIST
            if (opcode == 0x40) return (op[2] & 7) == 1; // VDPPS XMM
            if (opcode >= 0x08 && opcode <= 0x0b) return true; // VROUNDPS/PD/SS/SD
            if (opcode >= 0x61 && opcode <= 0x63) return op[2] == 0x79 && (op[4] & 0xc0) == 0xc0;
            return opcode == 0x06 || opcode == 0x46 || // VPERM2F128 / VPERM2I128
                   opcode == 0x00 || opcode == 0x01 || opcode == 0x02 || opcode == 0x04 || opcode == 0x05 ||
                   opcode == 0x18 || opcode == 0x19 || opcode == 0x1d || opcode == 0x20 || opcode == 0x21 || opcode == 0x0c || opcode == 0x0d ||
                   opcode == 0x0e || opcode == 0x0f || opcode == 0x14 || opcode == 0x15 || opcode == 0x16 ||
                   opcode == 0x17 || opcode == 0x22 || opcode == 0x38 || opcode == 0x39 || opcode == 0x4a || opcode == 0x4b || opcode == 0x4c;
        default:
            return false;
        }
    }

    // Keep this paired with correction(). Use only decoded bytes inside
    // this instruction, conservatively declining any possible pattern.
    static bool block_guard_eligible(const uint8_t* op, size_t size) {
        if (size == 2 && ((op[0] == 0x75 && op[1] >= 222 && op[1] <= 250) ||
                          (op[0] == 0xf3 && (op[1] == 0xa4 || op[1] == 0xaa))))
            return false;
        return native_guard_eligible(op, size);
    }

    static bool native_guard_eligible(const uint8_t* op, size_t size) {
        if (x87::candidate(op, size) || possible_cache(op, size)) return false;
        if (size >= 5 && size <= store_max_size && possible_store(op,size) &&
            decode_store_imm({op,size}).length == size) return false;
        if (size < 3 || size > checked_vex_max_size) return true;
        if (possible_insertq(op, size, size)) return false;
        // Wide moves, including stack SIB operands, need checked 32-byte
        // transfers even when Unicorn reports a complete SSE translation.
        if (op[0] == 0xc5 && size >= 4) {
            // Leave half stores to vector_step. Unicorn can commit the
            // mapped prefix of a store before a split-page fault.
            if (op[2] == 0x10 || op[2] == 0x11) {
                const auto pp = op[1] & 3;
                if (pp >= 2) return op[3] < 0xc0 || (op[1] & 4);
                return !(op[1] & 4) && (pp == 1 || (op[1] & 0x78) == 0x78);
            }
            if (op[2] == 0x28 || op[2] == 0x29) return (op[1] & 7) != 4;
            if (op[2] == 0x2a || (op[2] == 0x2c && (op[1] & 3) != 3)) return true;
        }
        if ((op[0] & 0xfe) == 0xc4) return !vex_may_need_hook(op, size);
        if (size == 3)
            return !((op[0] == 0x8b && op[1] == 0x45 && int8_t(op[2]) >= -88 && int8_t(op[2]) <= -64) ||
                     (op[0] == 0x8a && op[1] == 0x4d && int8_t(op[2]) <= -33));
        if (size == 4)
            return !((op[0] == 0x83 && op[1] == 0x7d && op[3] == 10) ||
                     (op[0] == 0x48 && op[1] == 0x8b && op[2] == 0x45 &&
                      int8_t(op[3]) >= -124 && int8_t(op[3]) <= -24));
        if (size == 5)
            return !complement_copy::bytes(op, {0x48,0x63,0x44,0x24});
        return true;
    }
#endif

    static Correction correction(const CheckedEngine& self, uint64_t pc, uint32_t size, const uint8_t* op) {
        const auto offset = pc % 4096;
        if (!op || (op[0] & 0xfe) == 0xc4 || possible_insertq(op, size, 4096 - offset) ||
            possible_cache(op, std::min<uint64_t>(size, 4096 - offset)) ||
            x87::candidate(op, std::min<uint64_t>(size, 4096 - offset)))
            return Correction::vex;
        if (self.service_stop) return Correction::none;
        if (size == 3) {
            if (op[0] == 0x8b && offset <= 4096 - 123 && op[1] == 0x45 && op[3] == 0x3b && op[4] == 0x45)
                return Correction::paeth;
            if (op[0] == 0x8a && offset <= 4096 - forward_copy::fill_width &&
                op[1] == 0x4d && self.checkpoint - pc >= forward_copy::fill_width)
                return Correction::fill;
        } else if (size == 4) {
#ifdef __ARM_FEATURE_AES
            if (op[0] == 0x83 && offset <= 4096 - aes_rounds::width && op[1] == 0x7d && op[3] == 10)
                return Correction::rounds;
#endif
            if (op[0] == 0x48 && offset <= 4096 - forward_copy::width &&
                op[1] == 0x8b && op[2] == 0x45 && op[4] == 0x48 && op[5] == 0x89 &&
                op[6] == 0xc1 && self.checkpoint - pc >= forward_copy::width)
                return Correction::copy;
        } else if (size == 5 && self.batch_complement_copy &&
                   offset <= 4096 - complement_copy::update_width &&
                   complement_copy::bytes(op, {0x48,0x63,0x44,0x24})) {
            return Correction::complement;
        }
        return Correction::none;
    }

    [[gnu::noinline]] static void apply_correction(
            uc_engine* uc, CheckedEngine& self, uint64_t pc, uint32_t size, const uint8_t* op, Correction kind) {
        if (!op) {
            op = self.checked.immutable_text(uc, pc);
            kind = correction(self, pc, size, op);
        }
        Emulation guest(self.checked);
        switch (kind) {
        case Correction::none: return;
#ifdef __ARM_FEATURE_AES
        case Correction::rounds: {
#ifdef PS5_TEST_DEADLINE_POLLS
            const auto before = self.remaining;
#endif
            if (!aes_rounds::batch(uc, self.checked, op, pc, self.checkpoint, self.remaining))
                self.halt(Reason::fault, "aes_round_commit_failed");
#ifdef PS5_TEST_DEADLINE_POLLS
            if (self.remaining < before) ++round_batches;
#endif
            return;
        }
#else
        case Correction::rounds: return;
#endif
        case Correction::paeth:
            if (!paeth::batch(uc, self.checked, op, pc, self.checkpoint, self.remaining))
                self.halt(Reason::fault, "paeth_commit_failed");
            return;
        case Correction::fill: {
#ifdef PS5_TEST_DEADLINE_POLLS
            const auto before = self.remaining;
#endif
            if (!forward_copy::batch<true>(uc, self.checked, op, self.remaining))
                self.halt(Reason::fault, "fill_commit_failed");
#ifdef PS5_TEST_DEADLINE_POLLS
            if (self.remaining < before) ++fill_batches;
#endif
            return;
        }
        case Correction::copy:
            if (!forward_copy::batch(uc, self.checked, op, self.remaining))
                self.halt(Reason::fault, "copy_commit_failed");
            return;
        case Correction::complement: {
#ifdef PS5_TEST_DEADLINE_POLLS
            const auto before = self.remaining;
#endif
            auto cancelled = [&] { return std::atomic_ref(self.cancelled).load(std::memory_order_relaxed) != 0; };
            auto poll = [&] { return !self.deadline_expired(); };
            if (!complement_copy::batch<false>(uc, self.checked, op, pc, self.checkpoint, self.remaining,
                                               self.worker.get(), poll, cancelled) ||
                !complement_copy::batch<true>(uc, self.checked, op, pc, self.checkpoint, self.remaining,
                                              self.worker.get(), poll, cancelled))
                self.halt(Reason::fault, self.worker && !self.worker->native()
                    ? "rosetta_batch_failed" : "complement_copy_commit_failed");
#ifdef PS5_TEST_DEADLINE_POLLS
            if (self.remaining < before) ++complement_batches;
#endif
            return;
        }
        case Correction::vex:
            const auto step = correct_vex(uc, self.checked, pc, size, self.resident_dispatch, self.scoped_vdivss);
            if (step.next) {
                if (uc_reg_write(uc, UC_X86_REG_RIP, &step.next) != UC_ERR_OK)
                    self.halt(Reason::fault, "invalid_instruction");
            } else if (step.detail) {
                const auto fault = self.tail_fault(step);
                self.fault_address = fault.fault;
                self.halt(Reason::fault, fault.detail);
            }
            return;
        }
    }

    static void execute_instruction(uc_engine* uc, CheckedEngine& self, uint64_t pc, uint32_t size) {
        self.mark_started();
        if (size == 1 || size == 2) {
            const auto* code = self.checked.cached_text(pc);
            if (!code) code = self.checked.immutable_text(uc, pc);
            if (!code || x87::candidate(code, std::min<uint64_t>(size, 4096 - pc % 4096)))
                return apply_correction(uc, self, pc, size, code, Correction::vex);
            if (size != 2 || !self.blocks || pc % 4096 > 4094) return;
            if (code[0] == 0x75) {
                if (!self.blocks->loop(uc,code,pc,self.remaining,self.checkpoint,self.service_stop))
                    self.halt(Reason::fault, "native_block_commit_failed");
            } else if (code[0] == 0xf3 && (code[1] == 0xa4 || code[1] == 0xaa)) {
                Emulation guest(self.checked);
                if (!self.blocks->string_op(uc,self.checked,code[1] == 0xa4,self.remaining))
                    self.halt(Reason::fault, "native_string_commit_failed");
            }
            return;
        }
        if (size < 3 || size > store_max_size) return;
        const auto* op = self.checked.cached_text(pc);
        if (size >= 5 && possible_store(op,4096-pc%4096) && split_store_fault(uc,self,pc,size,op)) return;
        if (size > checked_vex_max_size) return;
        // Cache only a static rejection. Stops, cancellation and accounting
        // have already run and a failed dynamic fast path is never cached.
        // Only the copy/fill classifiers depend on the distance to a
        // checkpoint. Keep all decisions within either span uncached.
        constexpr auto span = std::max(forward_copy::width, forward_copy::fill_width);
        if (self.blocks && op && !self.service_stop && self.checkpoint - pc >= span) {
            auto& decision = self.checked.decision(pc);
            const auto key = uint8_t(size | (self.batch_complement_copy ? 16 : 0));
            if (decision == key) {
                ++self.blocks->plain_hits;
                return;
            }
            const auto kind = correction(self, pc, size, op);
            if (kind == Correction::none) decision = key;
            else apply_correction(uc, self, pc, size, op, kind);
            return;
        }
        const auto kind = correction(self, pc, size, op);
        // Keep the common instruction callback a leaf. An unclassified page
        // or an instruction needing correction takes the outlined path.
        if (kind != Correction::none) apply_correction(uc, self, pc, size, op, kind);
    }

    [[gnu::noinline]] static void poll_and_execute(uc_engine* uc, CheckedEngine& self, uint64_t pc, uint32_t size) {
        if (self.deadline_expired()) return self.halt(Reason::cancelled, "deadline");
        execute_instruction(uc, self, pc, size);
    }

    static void instruction(uc_engine* uc, uint64_t pc, uint32_t size, void* arg) try {
        auto& self = *static_cast<CheckedEngine*>(arg);
        self.instruction_pc = pc;
        self.save_tail(0);
        if (self.at_stop(pc)) return self.halt(Reason::stopped);
        if (!self.remaining) return self.halt(Reason::budget);
        if (std::atomic_ref(self.cancelled).load(std::memory_order_relaxed)) return self.halt(Reason::cancelled, "cancelled");
#ifdef PS5_FEXCORE
        if (self.single_fallback) {
            // One unit was lent to the fallback. Keep the real quantum's
            // deadline cadence, even though every slice ends at zero.
            --self.remaining;
            if (!((self.fallback_start - 1) & 1023)) return poll_and_execute(uc, self, pc, size);
            return execute_instruction(uc, self, pc, size);
        }
        if (self.executor) {
            // A checked TCG guard can call us at a deadline poll with its
            // GPR assignments live. Finish that poll in the owning engine.
            if (!self.mixed_loop && self.remaining != self.fallback_start &&
                ((self.remaining - 1) & 1023) && self.executor->entry(pc)) {
                self.reentry_pc = pc;
                self.reenter = true;
                return self.halt(Reason::stopped);
            }
        }
#endif
        if ((--self.remaining & 1023) == 0) return poll_and_execute(uc, self, pc, size);
        execute_instruction(uc, self, pc, size);
    } catch (...) {
        static_cast<CheckedEngine*>(arg)->halt(Reason::fault, "instruction_callback_failed");
    }

    void classify_interrupt(uc_engine* uc, uint32_t vector) {
        // INT $3 also raises vector 3. Only the single-byte INT3 is a service trap.
        if (vector == 3) {
            uint8_t opcode{};
            const auto* cached = resident ? checked.cached_text(instruction_pc) : nullptr;
            if ((cached || uc_mem_read(uc, instruction_pc, &opcode, 1) == UC_ERR_OK) &&
                (cached ? *cached : opcode) == 0xcc) {
                reason = Reason::service;
                detail = "int3";
                return;
            }
        }
        reason = Reason::fault;
        detail = "unsupported_interrupt";
    }

    static void interrupt(uc_engine* uc, uint32_t vector, void* arg) {
        static_cast<CheckedEngine*>(arg)->classify_interrupt(uc, vector);
        uc_emu_stop(uc);
    }

    static void syscall(uc_engine*, void* arg) {
        static_cast<CheckedEngine*>(arg)->halt(Reason::fault, "unsupported_syscall");
    }

    void* tsc_context{};
    uint64_t (*tsc_read)(void*){};
    std::array<uc_hook, 2> tsc_hooks{};

    // Checked FEX declines these instructions to Unicorn, which checks
    // capabilities and privilege before consulting the instruction hooks.
    template<bool serial>
    static int timestamp(uc_engine* uc, void* arg) noexcept {
        auto& self = *static_cast<CheckedEngine*>(arg);
        if (!self.tsc_read) return 0;
        try {
            uc_x86_msr aux{0xc0000103, 0}; // IA32_TSC_AUX
            if constexpr (serial) check(uc_reg_read(uc, UC_X86_REG_MSR, &aux));
            const uint64_t tick = self.tsc_read(self.tsc_context);
            uint64_t low = uint32_t(tick), high = tick >> 32, id = uint32_t(aux.value);
            int registers[]{UC_X86_REG_RAX, UC_X86_REG_RDX, UC_X86_REG_RCX};
            void* values[]{&low, &high, &id};
            check(uc_reg_write_batch(uc, registers, values, serial ? 3 : 2));
        } catch (...) {
            self.halt(Reason::fault, "scoped_tsc_failed");
        }
        return 1;
    }

    static bool invalid_access(uc_engine*, uc_mem_type, uint64_t address, int, int64_t, void* arg) {
        static_cast<CheckedEngine*>(arg)->fault_address = address;
        return false; // Never map or retry an access from the fault handler.
    }

    // A pre-access hook drains before Unicorn loads or stores the operand.
    // Remapping a page from a fault hook can invalidate the active translation.
    static void gpu_access(uc_engine* uc, uc_mem_type kind, uint64_t address, int width, int64_t, void* arg) {
        auto& self = *static_cast<CheckedEngine*>(arg);
        try {
            // The previous frame has already retired (the initial slot is empty).
            // Forward the current ticket only to an exact guest poll. The worker
            // never accesses guest memory. Restore the word before real publication.
            if (self.ticket && address == self.ticket->address && width == 8 && self.prior_ticket) {
                // A guest acknowledgement after the poll belongs to the next
                // generation. Its value supersedes the outstanding GPU store.
                if (kind == UC_MEM_WRITE) self.ticket_rewritten = true;
                return;
            }
            if (kind == UC_MEM_READ && self.ticket && address == self.ticket->address && width == 8) {
                uint64_t previous{};
                if (uc_mem_read(uc, address, &previous, 8) == UC_ERR_OK &&
                    uc_mem_write(uc, address, &*self.ticket->virtual_ticket, 8) == UC_ERR_OK) {
                    self.prior_ticket = previous;
                    return;
                }
            }
            self.synchronize(address, width, kind == UC_MEM_WRITE, true);
            // Retirement can publish the very bytes this access consumes.
            if (self.uma_reads && width > 0)
                self.uma_reads->access(address, width, kind == UC_MEM_WRITE);
        } catch (...) {
            self.halt(Reason::fault, "gpu_retirement_failed");
        }
    }

    uc_hook gpu_hook{};
    uint64_t hook_begin{}, hook_end{};

    Registers state() const {
#ifdef PS5_NATIVE_RESIDENT_DISPATCH
        if (resident) {
            std::array<uint64_t, 12> result;
            uc_x86_read_resident_dispatch_regs(engine.get(), result.data());
            auto regs = std::bit_cast<Registers>(result);
#ifdef PS5_FEXCORE
            if (lazy) lazy->overlay(regs);
#endif
            return regs;
        }
#endif
        static constexpr std::array<int, 12> registers{
            UC_X86_REG_RIP, UC_X86_REG_RSP, UC_X86_REG_FS_BASE, UC_X86_REG_RAX,
            UC_X86_REG_RDI, UC_X86_REG_R11, UC_X86_REG_RSI, UC_X86_REG_RDX,
            UC_X86_REG_RCX, UC_X86_REG_R8, UC_X86_REG_R9, UC_X86_REG_RBP,
        };
        Registers state{};
        std::array<void*, registers.size()> values{
            &state.rip, &state.rsp, &state.fs, &state.rax, &state.rdi, &state.r11,
            &state.rsi, &state.rdx, &state.rcx, &state.r8, &state.r9, &state.rbp,
        };
        check(uc_reg_read_batch(engine.get(), registers.data(), values.data(), values.size()));
        return state;
    }

public:
    CheckedEngine() : CheckedInstructionState{} {
        // Unicorn's arm64 code generator can trap during initialization
        // if a host sandbox prevents discovery of the cache line size.
        uint64_t line{};
        size_t length = sizeof(line);
        if (sysctlbyname("hw.cachelinesize", &line, &length, nullptr, 0) || !line)
            throw std::runtime_error("unicorn_host_cache_unavailable");
        uc_engine* raw{};
        check(uc_open(UC_ARCH_X86, UC_MODE_64, &raw));
        engine.reset(raw);
        uc_hook hook;
        check(uc_hook_add(raw, &hook, UC_HOOK_CODE, reinterpret_cast<void*>(instruction), this, 1, 0));
        check(uc_hook_add(raw, &hook, UC_HOOK_INTR, reinterpret_cast<void*>(interrupt), this, 1, 0));
        check(uc_hook_add(raw, &hook, UC_HOOK_MEM_INVALID,
                          reinterpret_cast<void*>(invalid_access), this, 1, 0));
        for (int op : {UC_X86_INS_SYSCALL, UC_X86_INS_SYSENTER})
            check(uc_hook_add(raw, &hook, UC_HOOK_INSN, reinterpret_cast<void*>(syscall), this, 1, 0, op));
        uint32_t mxcsr = 0x1f80; // x86 reset value, masked exceptions and nearest-even.
        check(uc_reg_write(raw, UC_X86_REG_MXCSR, &mxcsr));
        uint16_t cw = 0x037f, empty = 0xffff;
        check(uc_reg_write(raw, UC_X86_REG_FPCW, &cw));
        check(uc_reg_write(raw, UC_X86_REG_FPTAG, &empty));
        initial = snapshot();
    }

#ifdef PS5_FEXCORE
    explicit CheckedEngine(FexMemory& memory) : CheckedEngine() { shared_memory = &memory; }
#endif

    void checkpoint_state(ps5::checkpoint::Archive&) override;
    bool checkpoint_view(uint64_t address, uint64_t size, unsigned flags,
                         bool gpu_read, bool gpu_write) const {
        const auto it = checked.mappings.upper_bound(address);
        return size && it != checked.mappings.end() && it->second.start <= address &&
               size <= it->first - address && it->second.flags == flags &&
               CheckedMemory::gpu_allowed(it->second, false) == gpu_read &&
               CheckedMemory::gpu_allowed(it->second, true) == gpu_write;
    }
protected:
    void transfer_state(ps5::checkpoint::Archive&, bool native_owner);
    std::vector<uint64_t> checkpoint_slots() const {
        std::vector<uint64_t> slots(threads.size());
        for (size_t i = 0; i < slots.size(); ++i)
            check(uc_context_reg_read(threads[i].saved.get(), UC_X86_REG_FS_BASE, &slots[i]));
        return slots;
    }
private:
#ifdef PS5_ARM_NATIVE_HEADER
    std::vector<uint8_t> validate_native_layout() const;
#endif
public:
    GuestMemory& memory() override { return checked; }

    // Check the original access before MMIO-style alignment or splitting.
    // Unicorn still reports some vector stores as separate writes. Preserve
    // up to one 64-byte operand across fragments of the same instruction.
    struct Tail {
        CheckedEngine* owner;
        uint64_t end;
        uc_hook hook{};
    };
    // Stable hook contexts. Each image can end at a different byte of an
    // otherwise private Unicorn page. FEX never maps the padded page.
    std::map<uint64_t, Tail> tails;
    uint64_t saved_end{};

    bool is_tail(uint64_t start, uint64_t end) const {
        const auto it = tails.find(start);
        return it != tails.end() && it->second.end == end;
    }

    // Checked operations bypass the Unicorn tail hook. The host page
    // exists, but guest access ends at the tail. Report the first denied
    // byte just as tail_access does for ordinary loads and stores.
    VectorStep tail_fault(VectorStep step) const {
        if (tails.empty() || !step.fault || !step.detail) return step;
        const auto tail = tails.find(*step.fault & ~uint64_t{4095});
        if (tail == tails.end()) return step;
        const std::string_view detail(step.detail);
        if (detail == "write_unmapped") step.detail = "write_protected";
        else if (detail == "read_unmapped") step.detail = "read_protected";
        else return step;
        step.fault = std::max(*step.fault, tail->second.end);
        return step;
    }
    std::array<uint8_t, 64> saved{};
    bool rejected_tail_write{};

    // The paired guard publishes two zeros on entry. Keep the classic
    // representation for external Unicorn builds and the comparison mode.
    void mark_started() {
#ifdef UC_X86_PAIRED_STORES
        if (paired_stores) { pending = 0; return; }
#endif
        started = true;
    }

    void save_tail(uint64_t count) {
#ifdef UC_X86_PAIRED_STORES
        if (paired_stores) { saved_bytes = count; return; }
#endif
        saved_start = count ? saved_end - count : UINT64_MAX;
    }

    uint64_t saved_tail() const {
#ifdef UC_X86_PAIRED_STORES
        if (paired_stores) return saved_bytes;
#endif
        return saved_start == UINT64_MAX ? 0 : saved_end - saved_start;
    }

    static void tail_access(uc_engine* uc, uc_mem_type type, uint64_t address, int width,
                            int64_t, void* arg) {
        const auto& tail = *static_cast<Tail*>(arg);
        auto& self = *tail.owner;
        // uc_emu_stop can finish the current store, including the valid
        // prefix of a rejected operand. Snapshot that prefix first.
        if (type == UC_MEM_WRITE && address < tail.end && !self.saved_tail()) {
            const auto count = tail.end - address;
            if (count > self.saved.size() ||
                uc_mem_read(uc, address, self.saved.data(), count) != UC_ERR_OK) {
                self.halt(Reason::fault, "tail_snapshot_failed");
                return;
            }
            self.saved_end = tail.end;
            self.save_tail(count);
        }
        if (address < tail.end && uint64_t(width) <= tail.end - address) return;
        if (type == UC_MEM_WRITE) self.rejected_tail_write = true;
        if (!self.fault_address) self.fault_address = std::max(address, tail.end);
        self.halt(Reason::fault, type == UC_MEM_WRITE ? "write_protected" : "read_protected");
    }

    void map_tail(uint64_t address, uint64_t size) override {
        if (address % 4096 || address > UINT64_MAX - 4096 || !size || size >= 4096 ||
            checked.device_page(address))
            throw std::invalid_argument("invalid_tail");
        const auto end = address + size;
        auto [it, added] = tails.emplace(address, Tail{this, end});
        if (!added) throw std::invalid_argument("invalid_tail");
        try {
            checked.record(address, size, 6, [&] {
                check(uc_mem_map(engine.get(), address, 4096, UC_PROT_READ | UC_PROT_WRITE));
                auto& tail = it->second;
                const auto status = uc_hook_add(engine.get(), &tail.hook, UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE,
                    reinterpret_cast<void*>(tail_access), &tail,
                    end > saved.size() ? end - saved.size() : 0, address + 4095);
                if (status != UC_ERR_OK) {
                    check(uc_mem_unmap(engine.get(), address, 4096));
                    check(status);
                }
            });
        } catch (...) {
            tails.erase(it);
            throw;
        }
#ifdef PS5_ARM_SERVICE_PROBE
        ++service_mutations;
#endif
    }

    void map(uint64_t address, uint64_t size, unsigned flags) override {
        if (!size || ((address | size) & 4095) || size > UINT64_MAX - address || flags > 7)
            throw std::invalid_argument("invalid_mapping");
        unsigned prot = ((flags & 4) >> 2) | (flags & 2) | ((flags & 1) << 2);
        checked.record(address, size, flags, [&] {
#ifdef PS5_FEXCORE
            if (shared_memory) {
                if (executor) executor->invalidate_jump_pages();
                auto* bytes = shared_memory->map(address, size, flags);
                auto result = uc_mem_map_ptr(engine.get(), address, size, prot, bytes);
                if (result != UC_ERR_OK) {
                    shared_memory->discard_unpublished(address, size);
                    check(result);
                }
                if (flags & 1) invalidate_initial_admission();
                return;
            }
#endif
            check(uc_mem_map(engine.get(), address, size, prot));
        });
#ifdef PS5_ARM_SERVICE_PROBE
        ++service_mutations;
#endif
    }

    void map_gpu_only(uint64_t address, uint64_t size) override {
#ifdef PS5_FEXCORE
        if (shared_memory) {
            if (!size || (address | size) % 16384 || size > UINT64_MAX-address)
                throw std::invalid_argument("invalid_mapping");
            join_gpu("mapping");
            auto& layout = checked.mappings;
            const auto end = address+size;
            const auto first = layout.upper_bound(address);
            if (first != layout.end() && first->second.start < end)
                throw std::runtime_error("overlapping_guest_mapping");
            // No CPU access means no Unicorn memory region is needed.
            // FexMemory owns exactly this allocation and charges the usual
            // budget. Its ordinary lookup rejects the device-only tag.
            auto* bytes = shared_memory->map_gpu_only(address,size);
            try {
                layout.emplace_hint(first,end,CheckedMemory::Mapping{address,0,CheckedMemory::gpu_only,bytes});
            } catch (...) {
                shared_memory->discard_unpublished(address,size);
                throw;
            }
            checked.device_begin = std::min(checked.device_begin,address);
            checked.device_end = std::max(checked.device_end,end);
#ifdef PS5_ARM_SERVICE_PROBE
            ++service_mutations;
#endif
            return;
        }
#endif
        Engine::map_gpu_only(address,size);
    }

#ifdef PS5_FEXCORE
    bool map_gpu_alias(uint64_t address, uint64_t source, uint64_t size) override {
        if (!shared_memory || executing || retirement_depth || !size ||
            size > UINT64_MAX-std::max(address,source)) return false;
        join_gpu("mapping");
        auto& layout = checked.mappings;
        const auto original = layout.find(source+size);
        if (original == layout.end() || original->second.start != source || !original->second.device)
            return false;
        const auto next = layout.upper_bound(address);
        if (next != layout.end() && next->second.start < address+size) return false;
        const auto sparse = checked.next_prt(address);
        if (sparse != checked.prt.end() && sparse->address < address+size) return false;

        // Stage the checked node first. Only an unattached device mapping
        // can share bytes without installing a guest CPU view in Unicorn.
        decltype(checked.mappings) staged;
        staged.emplace(address+size,CheckedMemory::Mapping{address,0,CheckedMemory::gpu_only,
                                                          original->second.device});
        if (!shared_memory->map_gpu_alias(address,source,size)) return false;
        layout.merge(staged);
        checked.device_begin = std::min(checked.device_begin,address);
        checked.device_end = std::max(checked.device_end,address+size);
#ifdef PS5_ARM_SERVICE_PROBE
        ++service_mutations;
#endif
        return true;
    }

    bool unmap_gpu_aliases(std::span<const uint64_t> addresses, uint64_t size) override {
        if (!shared_memory || executing || retirement_depth || !shared_memory->has_gpu_aliases()) return false;
        join_gpu("mapping");
        auto& layout = checked.mappings;
        for (auto at : addresses) {
            const auto it = layout.find(at+size);
            if (it == layout.end() || it->second.start != at || !it->second.device) return false;
        }
        return shared_memory->unmap_gpu_aliases(addresses,size,[&] {
            // These pages never had Unicorn translations. Retire all
            // consumers together while the FEX allocation is still live.
            if (executor) executor->invalidate_jump_pages();
            if (uma_reads)
                for (auto at : addresses) uma_reads->access(at,size,true);
#ifdef PS5_ARM_NATIVE_HEADER
            checked.clear_grants();
#endif
            checked.invalidate_text();
            for (auto at : addresses) layout.erase(at+size);
#ifdef PS5_ARM_SERVICE_PROBE
            ++service_mutations;
#endif
        });
    }
#endif

private:
    void ensure_gpu_hook(std::span<const GpuWriteRange> ranges) {
        // Hook ranges are inclusive and test the start of an operand. Include
        // the preceding 63 bytes for a crossing 64-byte access.
        uint64_t begin = ranges.front().address > 63 ? ranges.front().address - 63 : 0;
        uint64_t end = ranges.back().address + ranges.back().size - 1;
        if (!gpu_hook || begin < hook_begin || end > hook_end) {
            if (gpu_hook) {
                begin = std::min(begin, hook_begin);
                end = std::max(end, hook_end);
                check(uc_hook_del(engine.get(), gpu_hook));
                gpu_hook = {};
            }
            check(uc_hook_add(engine.get(), &gpu_hook, UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE,
                              reinterpret_cast<void*>(gpu_access), this, begin, end));
            hook_begin = begin;
            hook_end = end;
            check(uc_ctl_flush_tb(engine.get()));
        }
    }

public:
#ifdef PS5_FEXCORE
    std::optional<GpuLease> pin_output(uint64_t address, uint64_t size, bool write) const {
        if (!shared_memory || retire || retirement_depth || gpu_failure ||
            !checked.ordinary_data(address, size, write) ||
            !(write ? gpu_writable(address, size) : gpu_readable(address, size))) return {};
        const auto span = shared_memory->shared_span(address, size, write);
        if (!span || span->guest_length != span->host_length) return {};
        return GpuLease{span->owner, span->generation, address, span->host_length,
                        span->guest_length, span->offset, size, span->base};
    }

    bool current_output(const GpuLease& lease, bool write) const {
        return shared_memory && !gpu_failure && shared_memory->current_span(lease, write) &&
               checked.ordinary_data(lease.address, lease.size, write) &&
               (write ? gpu_writable(lease.address, lease.size) : gpu_readable(lease.address, lease.size));
    }

    void commit_output(const GpuLease& lease) {
        // retire_gpu_writes removes the callback and checked fences before
        // entering owner publication. Never drain recursively from here.
        if (retire || !current_output(lease, true) || shared_memory->has_gpu_fences())
            throw std::invalid_argument("invalid_gpu_lease");
        // Ordinary shared ranges cannot cover executable or hooked memory.
        checked.invalidate_write(lease.address, lease.size);
#ifdef PS5_ARM_NATIVE_HEADER
        checked.clear_grants();
#endif
#ifdef PS5_ARM_SERVICE_PROBE
        ++service_mutations;
#endif
        if (uma_reads) uma_reads->access(lease.address, lease.size, true);
    }
#endif

    std::shared_ptr<const GpuVersion> version() const {
        if (gpu_failure) std::rethrow_exception(gpu_failure);
        return retained;
    }

    void retain_output(std::shared_ptr<const GpuVersion> next) {
        if (gpu_failure) std::rethrow_exception(gpu_failure);
        if (!next || !next->sequence || !next->materialize || retirement_depth ||
            (retained && next->sequence <= retained->sequence))
            throw std::invalid_argument("invalid_gpu_version");
        const auto& lease = next->lease;
        if (retained) {
            const auto& old = retained->lease;
            // A full replacement inherits exactly the same fence. Its
            // callback selects the latest version at the time of access.
            if (old.address == lease.address && old.size == lease.size &&
                old.owner == lease.owner && old.generation == lease.generation &&
                current_gpu(*this, lease, true)) {
                retained = std::move(next);
                return;
            }
        }
        join_gpu("eviction");
        if (!current_gpu(*this, lease, true)) throw std::invalid_argument("invalid_gpu_lease");
        auto publish = [this] {
            auto completed = std::move(retained);
            if (!current_gpu(*this, completed->lease, true))
                throw std::invalid_argument("stale_gpu_version");
            completed->materialize();
            commit_gpu(*this, completed->lease);
        };
        const bool pending = defer_gpu_writes(std::array{GpuWriteRange{lease.address, lease.size}}, publish);
        retained = std::move(next);
        if (!pending) {
            try { publish(); }
            catch (...) {
                gpu_failure = std::current_exception();
                throw;
            }
        }
    }

    void watch_outputs(uint32_t sequence, std::span<const GpuWriteRange> ranges, std::FILE* log) {
        if (ranges.empty()) return;
        if (!sequence || !log) throw std::invalid_argument("invalid_uma_observation");
        for (const auto& range : ranges)
            if (!gpu_writable(range.address, range.size))
                throw std::invalid_argument("invalid_uma_output");
        if (!uma_reads) uma_reads = std::make_unique<UmaReads>(log);
        for (const auto& range : ranges) uma_reads->publish(sequence, range.address, range.size);
        const auto live = uma_reads->ranges();
        ensure_gpu_hook(live);
#ifdef PS5_FEXCORE
        // Writes can shrink the byte set between publications. Retaining
        // conservative page watches until the next update avoids changing
        // checked grants from a running instruction hook.
        if (shared_memory) shared_memory->watch_gpu_reads(live);
#endif
    }

    bool defer_gpu_writes(std::span<const GpuWriteRange> ranges, std::function<void()> callback) override {
        if (gpu_failure) std::rethrow_exception(gpu_failure);
        if (retire || !callback || ranges.empty()) return false;
#ifdef PS5_FEXCORE
        // VA fences cannot observe a conflicting access through another view.
        if (shared_memory && shared_memory->has_gpu_aliases())
            for (const auto& r : ranges)
                if (shared_memory->overlaps_gpu_alias(r.address,r.size)) return false;
#endif
        fenced.clear();
        std::optional<GpuWriteRange> next_ticket;
        std::vector<GpuLease> readers;
        for (const auto& range : ranges) {
            if (range.virtual_ticket) {
                if (next_ticket || range.size != 8 || range.address % 8 || checked.device_page(range.address)) return false;
                next_ticket = range;
            }
            if (range.read_only) {
                if (range.virtual_ticket) return false;
                auto lease = pin_gpu(*this, range.address, range.size, false);
                if (!lease) return false;
                readers.push_back(std::move(*lease));
            } else if (!gpu_writable(range.address, range.size)) return false;
            fenced.push_back(range);
        }
        if (next_ticket) {
            const auto at = next_ticket->address;
            for (const auto& range : fenced)
                if (!range.virtual_ticket && range.address < at + 8 && at < range.address + range.size)
                    return false;
        }
        std::sort(fenced.begin(), fenced.end(), [](auto a, auto b) { return a.address < b.address; });
        // Overlapping aliases take the strongest access mode. Keep adjacent
        // reads and writes distinct so a read ending at a label need not wait.
        size_t used = 0;
        for (const auto& range : fenced) {
            if (used) {
                auto& last = fenced[used - 1];
                const auto end = last.address + last.size;
                if (range.address < end || (range.address == end && last.read_only == range.read_only)) {
                    last.size = std::max(last.size, range.address + range.size - last.address);
                    last.read_only &= range.read_only;
                    continue;
                }
            }
            fenced[used++] = range;
        }
        fenced.resize(used);
        if (!readers.empty()) {
            // Pin physical backing through the join. Unmap and protection
            // changes must drain the submission before changing generation.
            callback = [this, pins = std::move(readers), join = std::move(callback)] {
                for (const auto& lease : pins)
                    if (!current_gpu(*this, lease, false))
                        throw std::runtime_error("stale_gpu_input");
                join();
            };
        }
        ensure_gpu_hook(fenced);
#ifdef PS5_FEXCORE
        if (checked_gpu_pages) shared_memory->fence_gpu_pages(fenced);
#endif
        ticket = next_ticket;
#ifdef PS5_ARM_SERVICE_PROBE
        ++service_mutations;
#endif
        retire = std::move(callback);
        return true;
    }

    void finish_gpu_writes() override { join_gpu("drain"); }

    void join_gpu(const char* trigger) {
        if (gpu_failure) std::rethrow_exception(gpu_failure);
        if (!retire) return;
        static const bool tracing = [] {
            const auto* value = std::getenv("PS5_UMA_TRACE");
            return value && std::string_view(value) == "1";
        }();
        struct Wait {
            const char* trigger;
            static uint64_t now() {
                return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
            }
            uint64_t start{tracing ? now() : 0};
            ~Wait() {
                if (tracing) std::fprintf(stderr, "uma_conflict\t%s\t%" PRIu64 "\t%" PRIu64 "\n",
                                          trigger, start, now());
            }
        } wait{trigger};
#ifdef PS5_ARM_OWNER
        if (fence_host) return fence_host->on_owner([this] { retire_gpu_writes(); });
#endif
        retire_gpu_writes();
    }

private:
    void retire_gpu_writes() {
#ifdef PS5_ARM_SERVICE_PROBE
        ++service_mutations;
#endif
        std::function<void()> callback;
        callback.swap(retire);
#ifdef PS5_FEXCORE
        // The owner publishes synchronously here. Failure poisons the
        // engine before another guest dispatch can observe the mapping.
        if (checked_gpu_pages) shared_memory->release_gpu_pages();
#endif
        try {
            fenced.clear();
            const auto address = ticket ? ticket->address : 0;
            const bool preserve = ticket_rewritten;
            uint64_t acknowledged{};
            if (preserve) check(uc_mem_read(engine.get(), address, &acknowledged, 8));
            if (prior_ticket) check(uc_mem_write(engine.get(), address, &*prior_ticket, 8));
            ticket_rewritten = false;
            prior_ticket.reset();
            ticket.reset();
            // A guest quantum can be suspended inside the callback with a
            // borrowed host pointer. Retirement may publish but cannot detach.
            struct Publishing {
                unsigned& depth;
                explicit Publishing(unsigned& d) : depth(d) { ++depth; }
                ~Publishing() { --depth; }
            } publishing(retirement_depth);
            callback();
            if (preserve) check(uc_mem_write(engine.get(), address, &acknowledged, 8));
        } catch (...) {
            gpu_failure = std::current_exception();
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
            checked.clear_grants();
#endif
            throw;
        }
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
        checked.clear_grants();
#endif
    }

private:
    void protect_pages(uint64_t address, uint64_t size, unsigned flags, CheckedMemory::GpuAccess gpu) {
        join_gpu("mapping");
#ifdef PS5_FEXCORE
        // Decline before protect_data can attach even one device page to Unicorn.
        if (shared_memory && shared_memory->overlaps_gpu_alias(address,size))
            throw std::invalid_argument("invalid_data_range");
#endif
        checked.protect_data(engine.get(), address, size, flags, gpu);
#ifdef PS5_ARM_SERVICE_PROBE
        ++service_mutations;
#endif
#ifdef PS5_FEXCORE
        if (executor) executor->invalidate_jump_pages();
        if (shared_memory) shared_memory->protect(address, size, gpu == CheckedMemory::gpu_only ? FexMemory::gpu_only : flags);
#endif
    }

public:
    void protect_data(uint64_t address, uint64_t size, unsigned flags) override {
        protect_pages(address, size, flags, CheckedMemory::gpu_match_cpu);
    }

    void protect_gpu_only(uint64_t address, uint64_t size) override {
        protect_pages(address, size, 0, CheckedMemory::gpu_only);
    }

    void protect_gpu_readonly(uint64_t address, uint64_t size) override {
        protect_pages(address, size, 6, CheckedMemory::gpu_read_only);
    }

private:
    // The one mapping excluded during preflight must be fully replaced
    // by a sparse range. All other CPU mappings remain hard conflicts.
    bool validate_prt_ranges(std::span<const PrtRange> ranges, uint64_t cut = 0, uint64_t bytes = 0) const {
        constexpr uint64_t limit = 0xfc00000000ULL, page = 16 * 1024;
        if (ranges.size() > 65536) throw std::invalid_argument("invalid_prt_range");
        uint64_t previous{};
        bool covered = !bytes;
        for (const auto& [address, size] : ranges) {
            if (!address || !size || (address | size) % page || address < previous ||
                address >= limit || size > limit - address)
                throw std::invalid_argument("invalid_prt_range");
            previous = address + size;
            auto it = checked.mappings.upper_bound(address);
            if (bytes && address <= cut && cut + bytes <= previous &&
                it != checked.mappings.end() && it->second.start == cut && it->first == cut + bytes) {
                covered = true;
                ++it;
            }
            if (it != checked.mappings.end() && it->second.start < previous)
                throw std::invalid_argument("invalid_prt_range");
        }
        return covered;
    }

    void publish_prt(std::vector<PrtRange>& replacement) noexcept {
        checked.prt.swap(replacement);
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
        checked.clear_grants();
#endif
#ifdef PS5_ARM_SERVICE_PROBE
        ++service_mutations;
#endif
    }

public:
    void set_prt_ranges(std::span<const PrtRange> ranges) override {
        validate_prt_ranges(ranges);
        std::vector<PrtRange> replacement(ranges.begin(), ranges.end());
        publish_prt(replacement);
    }

#ifdef PS5_FEXCORE
    bool detach_prt(uint64_t address, uint64_t size, std::span<const PrtRange> ranges) {
        if (!shared_memory || retire || gpu_failure || retirement_depth || shared_memory->has_gpu_fences() ||
            !address || !size || (address | size) % (16 * 1024) ||
            !checked.ordinary_data(address, size, true) || !gpu_writable(address, size)) return false;
        const auto region = checked.mappings.upper_bound(address);
        const auto end = address + size;
        if (region->second.start != address || region->first != end ||
            !shared_memory->host_lookup(address, size, 6)) return false;

        // A protection change may have merged multiple Unicorn mappings in
        // our checked view. Avoid any multi-region unmap or backend split.
        uc_mem_region* regions{};
        uint32_t count{};
        if (uc_mem_regions(engine.get(), &regions, &count) != UC_ERR_OK) return false;
        const bool single = std::ranges::any_of(std::span(regions, count), [&](const auto& r) {
            return r.begin == address && r.end == end - 1 && r.perms == (UC_PROT_READ | UC_PROT_WRITE);
        });
        uc_free(regions);
        if (!single || !validate_prt_ranges(ranges, address, size)) return false;
        std::vector<PrtRange> replacement(ranges.begin(), ranges.end());

        // No guest execution or callbacks can refill these caches between
        // preflight and detach. All fallible flushes must precede removal.
        check(uc_ctl_flush_tlb(engine.get()));
        check(uc_ctl_flush_tb(engine.get()));
        if (executor) executor->invalidate_jump_pages();
        shared_memory->unmap_data(address, size, [&] { check(uc_mem_unmap(engine.get(), address, size)); });
        checked.mappings.erase(region);
        if (uma_reads) uma_reads->access(address, size, true);
        checked.invalidate_text();
        publish_prt(replacement);
        return true;
    }
#endif

    bool gpu_readable(uint64_t address, uint64_t size) const override {
        return checked.gpu_readable(address, size);
    }

    bool gpu_writable(uint64_t address, uint64_t size) const override {
        return checked.gpu_readable(address, size, true);
    }

    void write(uint64_t address, std::span<const uint8_t> bytes) override {
        if (bytes.empty()) return;
#ifdef PS5_ARM_SERVICE_PROBE
        ++service_mutations;
#endif
        synchronize(address, bytes.size(), true, checked.emulating);
        write_synchronized(address, bytes);
    }

private:
    void invalidate_initial_admission() {
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
        // A generated owner must start with the image it admitted. Once the
        // guest has run, text changes use the normal checked recovery path.
        if (admitted && !began_execution()) admitted = false;
#endif
    }

    void write_synchronized(uint64_t address, std::span<const uint8_t> bytes) {
        // Host writes can replace guest read-only instructions. Unicorn may
        // retain their old translation even when the byte cache is invalid.
        bool may_have_code = !threads.empty();
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
        // Bounded preparation can warm checked code and match an image
        // before create(). A later host patch must revoke both decisions.
        may_have_code |= preparation_started;
#endif
        if (may_have_code && checked.overlaps_immutable_code(address, bytes.size())) {
            invalidate_initial_admission();
            if (!threads.empty()) check(uc_ctl_flush_tb(engine.get()));
#ifdef PS5_FEXCORE
            if (executor) executor->invalidate(address, bytes.size());
#endif
        }
        checked.invalidate_write(address, bytes.size());
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
        checked.span_stats.attempt();
        // A successful lookup requires RW and forbids X on every page of
        // one shared allocation. Without the page fence table, stay on
        // Unicorn for the entire lifetime of a pending publication.
        constexpr uint64_t limit = uint64_t{1} << 47;
        if (checked.host_spans && address < limit && bytes.size() <= limit - address &&
            (!retire || checked_gpu_pages) &&
            (checked.data_grant(address, address + bytes.size(), 2) ||
             checked.ordinary_data(address, bytes.size(), true))) {
            if (auto* dst = shared_memory->host_lookup(address, bytes.size(), 6)) {
                std::memmove(dst, bytes.data(), bytes.size());
                checked.span_stats.direct(bytes.size());
                if (uma_reads) uma_reads->access(address, bytes.size(), true);
                return;
            }
        }
#endif
        checked.transfer<true>(engine.get(),address,bytes.data(),bytes.size());
        if (uma_reads) uma_reads->access(address, bytes.size(), true);
    }

public:
    void read(uint64_t address, std::span<uint8_t> bytes) override {
        synchronize(address, bytes.size(), false, checked.emulating);
        if (bytes.empty() || checked.read_cached_text(address, bytes)) return;
        if (checked.read_prt(engine.get(), address, bytes)) return;
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
        // Resolve only after synchronization. Host reads, even of a virtual
        // ticket, must observe publication or the sticky retirement failure.
        // A full-width hit is one readable uc_mem_map_ptr backing. A tail,
        // an allocation crossing or a privileged read can still need Unicorn.
        constexpr uint64_t limit = uint64_t{1} << 47;
        if (use_hosts && address < limit && bytes.size() <= limit - address) {
            if (const auto* src = shared_memory->host_lookup(address, bytes.size(), 4)) {
                std::memmove(bytes.data(), src, bytes.size());
                return;
            }
            // Engine::read already permits instruction inspection on execute-only
            // pages. This is not a data grant. text() checks the current page
            // for executable, nonwritable shared backing. No byte on that page
            // can belong to a deferred GPU write, which requires ordinary RW.
            // Keep every crossing on the backend and never retain a pointer.
            if (bytes.size() <= 4096 - address % 4096) {
                if (const auto* src = shared_memory->text(address)) {
                    std::memmove(bytes.data(), src, bytes.size());
#ifdef PS5_ARM_NATIVE_READ_STATS
                    ++text_reads;
                    deferred_text_reads += bool(retire);
#endif
                    return;
                }
            }
        }
#ifdef PS5_ARM_NATIVE_READ_STATS
        if (use_hosts) ++backend_reads;
#endif
#endif
        checked.transfer<false>(engine.get(),address,bytes.data(),bytes.size());
    }

private:
    void initialize_thread(Registers regs) {
        // Always start with pristine general, SIMD, flag and segment registers.
        spill_resident();
        check(uc_context_restore(engine.get(), initial.get()));
        auto set = [&](int id, uint64_t value) { check(uc_reg_write(engine.get(), id, &value)); };
        set(UC_X86_REG_RIP, regs.rip);
        set(UC_X86_REG_RSP, regs.rsp);
        set(UC_X86_REG_FS_BASE, regs.fs);
        set(UC_X86_REG_RAX, regs.rax);
        set(UC_X86_REG_RDI, regs.rdi);
        set(UC_X86_REG_R11, regs.r11);
        set(UC_X86_REG_RSI, regs.rsi);
        set(UC_X86_REG_RDX, regs.rdx);
        set(UC_X86_REG_RCX, regs.rcx);
        set(UC_X86_REG_R8, regs.r8);
        set(UC_X86_REG_R9, regs.r9);
        set(UC_X86_REG_RBP, regs.rbp);
    }

public:
#ifdef PS5_NATIVE_SCOPED_RET
    void offer_comparison_resume(unsigned thread, const Registers& r) {
        auto& t = threads.at(thread);
        t.owner_pending = t.resumed_service && t.resumed_service == r.rip &&
                          t.service_rsp == r.rsp && !t.caller;
    }
    bool consume_owner_resume(unsigned thread) {
        auto& t = threads.at(thread);
        return std::exchange(t.owner_pending, false) && admitted && require_admission &&
               !t.service_stop && t.service_epoch == shared_memory->text_epoch();
    }
    void offer_scoped_return(unsigned thread, const Exit& trap, uint64_t caller) {
        auto& t = threads.at(thread);
        if (admitted && t.resumed_service && t.resumed_service == trap.state.rip &&
            trap.reason == Reason::service && trap.detail == "int3" && trap.trap_pc == t.resumed_service - 1) {
            t.caller = caller;
            t.owner_pending = caller != 0;
        }
    }
#endif
    void reset_thread(unsigned thread, Registers regs) override {
#ifdef PS5_ARM_WORKER_SHADOW
        discard_shadow(thread);
#endif
        auto& slot = threads.at(thread);
        initialize_thread(regs);
        check(uc_context_save(engine.get(), slot.saved.get()));
#ifdef PS5_ARM_NATIVE_HEADER
        slot.resumed_service = 0;
#ifdef PS5_NATIVE_SCOPED_RET
        slot.caller = 0;
        slot.owner_pending = false;
#endif
#endif
        slot.service_stop = 0;
        slot.at_service = false;
    }

    unsigned create(Registers regs) override {
        initialize_thread(regs);
        threads.push_back({snapshot()});
        return threads.size() - 1;
    }

    void set_service_stop(unsigned thread, uint64_t entry) override {
        auto& t = threads.at(thread);
        if (entry && !checked.immutable_text(engine.get(), entry))
            throw std::runtime_error("invalid_service_entry");
        if (t.service_stop != entry) t.at_service = false;
        t.service_stop = entry;
    }

    void service_ret(unsigned thread, uint64_t entry, uint64_t rsp,
                     uint64_t ret_instruction, uint64_t value) override {
        auto& t = threads.at(thread);
        auto* context = t.saved.get();
        uint64_t pc{}, sp{};
        read_register(context, UC_X86_REG_RIP, &pc);
        read_register(context, UC_X86_REG_RSP, &sp);
        if (!t.at_service || t.service_stop != entry || pc != entry || sp != rsp)
            throw std::runtime_error("invalid_service_context");
        const auto* op = checked.immutable_text(engine.get(), ret_instruction);
        if (!op || *op != 0xc3 || ret_instruction == entry)
            throw std::runtime_error("invalid_service_ret");
#ifdef PS5_ARM_WORKER_SHADOW
        discard_shadow(thread);
#endif
        write_register(context, UC_X86_REG_RAX, &value);
        write_register(context, UC_X86_REG_RIP, &ret_instruction);
        t.at_service = false;
    }

    void set_rax(unsigned thread, uint64_t value) override {
#ifdef PS5_ARM_WORKER_SHADOW
        discard_shadow(thread);
#endif
        auto* context = threads.at(thread).saved.get();
#ifdef UC_X86_RESIDENT_RAX
        if (resident == context) {
#ifdef PS5_FEXCORE
            if (lazy && lazy->write_pending(UC_X86_REG_RAX, value)) return;
#endif
            uc_x86_write_resident_rax(engine.get(), value);
            return;
        }
#endif
        write_register(context, UC_X86_REG_RAX, &value);
    }

    std::optional<PreservedGprs> observe_preserved_gprs(unsigned thread) const override {
        if (executing || retirement_depth || gpu_failure || thread >= threads.size()) return std::nullopt;
        auto* context = threads[thread].saved.get();
        if (!context) return std::nullopt;
        PreservedGprs out;
        // Only the resident can own pending writes. read_register would
        // materialize them and change the next dispatch.
#ifdef PS5_FEXCORE
        if (context == resident && lazy && lazy->pending_preserved_gprs(out)) return out;
#endif
        constexpr int ids[]{UC_X86_REG_RBX, UC_X86_REG_R12, UC_X86_REG_R13, UC_X86_REG_R14, UC_X86_REG_R15};
        void* values[]{&out.rbx, &out.r12, &out.r13, &out.r14, &out.r15};
        const auto status = context == resident
            ? uc_reg_read_batch(engine.get(), ids, values, std::size(ids))
            : uc_context_reg_read_batch(context, ids, values, std::size(ids));
        if (status != UC_ERR_OK) return std::nullopt;
        return out;
    }

    JumpState jump_state(unsigned thread) override {
        auto* context = threads.at(thread).saved.get();
        JumpState state{};
        read_register(context, UC_X86_REG_RBX, &state.rbx);
        read_register(context, UC_X86_REG_R12, &state.r12);
        read_register(context, UC_X86_REG_R13, &state.r13);
        read_register(context, UC_X86_REG_R14, &state.r14);
        read_register(context, UC_X86_REG_R15, &state.r15);
        read_register(context, UC_X86_REG_FPCW, &state.fpcw);
        read_register(context, UC_X86_REG_MXCSR, &state.mxcsr);
        return state;
    }

    std::array<float, 2> scalar_args(unsigned thread) override {
        auto* context = threads.at(thread).saved.get();
        std::array<float, 4> x{}, y{};
        read_register(context, UC_X86_REG_XMM0, x.data());
        read_register(context, UC_X86_REG_XMM1, y.data());
        return {x[0], y[0]};
    }

    void set_scalar_result(unsigned thread, float value) override {
#ifdef PS5_ARM_WORKER_SHADOW
        discard_shadow(thread);
#endif
        auto* context = threads.at(thread).saved.get();
        std::array<float, 4> lanes{};
        read_register(context, UC_X86_REG_XMM0, lanes.data());
        lanes[0] = value;
        write_register(context, UC_X86_REG_XMM0, lanes.data());
    }

    double double_arg(unsigned thread, unsigned index) override {
        if (index > 1) throw std::invalid_argument("invalid_double_arg");
        std::array<uint64_t, 2> xmm{};
        read_register(threads.at(thread).saved.get(), index ? UC_X86_REG_XMM1 : UC_X86_REG_XMM0, xmm.data());
        return std::bit_cast<double>(xmm[0]);
    }

    void set_double_result(unsigned thread, double value) override {
#ifdef PS5_ARM_WORKER_SHADOW
        discard_shadow(thread);
#endif
        auto* context = threads.at(thread).saved.get();
        std::array<uint64_t, 2> xmm{};
        read_register(context, UC_X86_REG_XMM0, xmm.data());
        xmm[0] = std::bit_cast<uint64_t>(value);
        write_register(context, UC_X86_REG_XMM0, xmm.data());
    }

    void set_r11(unsigned thread, uint64_t value) override {
#ifdef PS5_ARM_WORKER_SHADOW
        discard_shadow(thread);
#endif
        write_register(threads.at(thread).saved.get(), UC_X86_REG_R11, &value);
    }

#ifdef PS5_NATIVE_CHECKED_RET
    const char* checked_return_mapping(uint64_t pc, uint64_t rsp, uint64_t stop) {
        const auto tail = tails.lower_bound(rsp & ~uint64_t{4095});
        if (tail != tails.end() && (rsp >= tail->second.end || tail->second.end - rsp <= saved.size()))
            return "tail";
        if (gpu_failure || pending_access(rsp, 8) || (uma_reads && uma_reads->overlaps(rsp, 8))) return "gpu";
        if (!checked.ordinary_data(rsp, 8, false)) return "stack_mapping";
        // Unicorn's next TB may translate ahead of its first stop hook.
        if (!checked.immutable_exec_range(stop, 4096 + 15)) return "target_mapping";
        const auto* opcode = checked.immutable_text(engine.get(), pc);
        if (!opcode || *opcode != 0xc3) return "opcode";
        return nullptr;
    }

#if (defined(PS5_ARM_SERVICE_RESUME) || defined(PS5_ARM_COLD_OWNER)) && defined(PS5_FEXCORE)
    // No Engine::read on this path. It can retire a pending producer or
    // invoke a callback. Copy only the operand from the checked shared map.
    static bool invoke_scalar(arm_native::ScalarRun& run, uint64_t plt, uint64_t slot,
                              uint64_t trap, uint64_t rsp, uint8_t* xmm) {
        auto& self = *static_cast<CheckedEngine*>(run.owner);
        auto& memory = *self.shared_memory;
        auto& policy = run.calls;
        const auto generation = memory.text_epoch();
        constexpr auto end = uint64_t{1} << 47;
        if (!trap || trap >= end - 1 || !rsp || (rsp & 15) != 8 || rsp >= end - 8 ||
            !slot || slot >= end - 8 || self.gpu_failure ||
            (self.retire && !memory.has_gpu_fences())) return false;

        auto cancelled = [&] {
            return std::atomic_ref(self.cancelled).load(std::memory_order_relaxed) ||
                   policy.cancel.stop_requested() ||
                   (policy.scoped && (policy.scoped->interrupted.load() || self.deadline_expired()));
        };
        auto read = [&](uint64_t address, auto& value) {
            if (self.pending_access(address, sizeof(value))) return false;
            auto* p = memory.lookup(address, sizeof(value), 4);
            if (!p) return false;
            std::memcpy(&value, p, sizeof(value));
            return true;
        };
        uint64_t ret{}, target{};
        uint16_t stub{};
        float argument;
        std::memcpy(&argument, xmm, sizeof(argument));
        auto* stats = policy.scoped ? policy.scoped->stats : nullptr;
        if (!std::isfinite(argument)) return false;
        if (!read(rsp, ret) || !ret || ret >= end - 4111 ||
            ret == trap || ret == trap + 1 || self.checkpoint == trap + 1) {
            if (stats) ++stats->stack;
            return false;
        }
        const auto helper = policy.admit(policy.context, trap, rsp, run.fs, ret, slot, plt);
        if (!helper) {
            if (stats) ++stats->site;
            return false;
        }
        if (!read(slot, target) || target != trap ||
            !read(trap, stub) || stub != 0xc3cc || !memory.text(trap) ||
            self.checked_return_mapping(trap + 1, rsp, ret) || generation != memory.text_epoch()) {
            if (stats) ++stats->binding;
            return false;
        }
        if (cancelled()) {
            if (stats) ++stats->cancelled;
            return false;
        }

        const auto start = stats ? Clock::now() : Clock::time_point{};
        const float result = helper(argument);
        if (stats) {
            stats->provider += Clock::now() - start;
            ++stats->direct;
        }
        std::memcpy(xmm, &result, sizeof(result));
        // The scalar result is now irreversible. The authoritative register
        // bank is live here, so a paused Unicorn context cannot commit RET.
        uint64_t live{};
        if (cancelled() || generation != memory.text_epoch() || (self.retire && !memory.has_gpu_fences()) ||
            self.checked_return_mapping(trap + 1, rsp, ret) ||
            !read(rsp, live) || live != ret || cancelled())
            policy.pending_ret = ret;
        else
            run.target = ret;
        return true;
    }
#endif

    std::optional<Exit> try_checked_service_ret(unsigned thread, uint64_t budget, Clock::time_point limit,
                                                uint64_t stop, const Exit& trap) override {
        if (trap.reason != Reason::service || trap.detail != "int3" ||
            trap.trap_pc != trap.state.rip - 1) return decline_ret("trap");
        return checked_service_ret(thread, budget, limit, stop, trap.state.rip, trap.state.rsp, false);
    }

    std::optional<Exit> checked_service_ret(unsigned thread, uint64_t budget, Clock::time_point limit,
                                             uint64_t stop, uint64_t pc, uint64_t rsp, bool loaded) {
        const auto& t = threads.at(thread);
        constexpr auto low_canonical_end = uint64_t{1} << 47;
        if (!pc || pc >= low_canonical_end) return decline_ret("trap");
        if (!stop || stop == pc || stop == pc - 1 || stop >= low_canonical_end - 4111)
            return decline_ret("stop");
        if (!rsp || (rsp & 7) || rsp >= low_canonical_end - 8) return decline_ret("rsp");
        if (!budget) return decline_ret("budget");
        if (t.service_stop || t.at_service) return decline_ret("service_stop");
        if (std::atomic_ref(cancelled).load(std::memory_order_relaxed)) return decline_ret("cancelled");
        if (auto why = checked_return_mapping(pc, rsp, stop)) return decline_ret(why);
        uint64_t word{};
#ifdef PS5_NATIVE_RESIDENT_DISPATCH
        // A scoped quantum has already restored this thread, even when
        // registers will be saved back to its context at every exit.
        const bool live = loaded || resident == t.saved.get();
        const bool read = live
            ? uc_x86_read_resident_stack_word(engine.get(), rsp, &word)
            : uc_mem_read(engine.get(), rsp, &word, sizeof(word)) == UC_ERR_OK;
#else
        const bool read = uc_mem_read(engine.get(), rsp, &word, sizeof(word)) == UC_ERR_OK;
#endif
        if (!read) return decline_ret("stack_read");
        if (word != stop) return decline_ret("target");
        if (std::atomic_ref(cancelled).load(std::memory_order_relaxed)) return decline_ret("cancelled");
        if (deadline_expired(limit)) return decline_ret("deadline");

        // Match the one-instruction guard and its polling/accounting cadence.
        deadline = limit;
        if (((budget - 1) & 1023) == 0 && deadline_expired()) return decline_ret("poll");
        std::array<uint64_t, 12> result;
#ifdef PS5_NATIVE_RESIDENT_DISPATCH
        auto* context = t.saved.get();
        const bool committed = live
            ? uc_x86_commit_resident_checked_ret(engine.get(), pc, rsp, stop, result.data())
            : uc_x86_commit_checked_ret(engine.get(), context, pc, rsp, stop, result.data());
#else
        const bool committed = uc_x86_commit_checked_ret(engine.get(), t.saved.get(), pc, rsp, stop, result.data());
#endif
        if (!committed) {
            if (!ret_diagnostics) return std::nullopt;
            // The public commit ABI exposes only a bool. Check the paused
            // context without modifying it, then classify by the last TCG
            // result. UC_ERR_INSN_INVALID is a correlation, not proof of #UD.
            const auto saved = t.saved.get();
            uint64_t rip{}, sp{};
            auto inspect = [&](int reg, uint64_t& value) {
                return (loaded || resident == saved) ? uc_reg_read(engine.get(), reg, &value)
                                         : uc_context_reg_read(saved, reg, &value);
            };
            if (inspect(UC_X86_REG_RIP, rip) != UC_ERR_OK || inspect(UC_X86_REG_RSP, sp) != UC_ERR_OK)
                return decline_ret("commit_unreadable");
            if (rip != pc || sp != rsp) return decline_ret("commit_state");
            if (last_resume == UC_ERR_INSN_INVALID) return decline_ret("commit_after_invalid");
            if (last_resume != UC_ERR_OK) return decline_ret("commit_after_error");
            return decline_ret("commit_after_ok");
        }
        remaining = budget - 1;
        checkpoint = instruction_pc = stop;
        service_stop = 0;
        save_tail(0);
        mark_started();
        fault_address.reset();
        rejected_tail_write = false;
        reason = Reason::stopped;
        detail = "";
        auto regs = std::bit_cast<Registers>(result);
#ifdef PS5_FEXCORE
        if (lazy && resident == t.saved.get()) lazy->overlay(regs, true);
#endif
        return Exit{Reason::stopped, regs, {}};
    }
#endif

#if defined(PS5_FEXCORE) && !defined(PS5_FEX_REPLAY)
    // Fuse only a same-register VMOVNTPS sequence with no interleaved
    // instructions. The initial store has a register base and optional SIB,
    // subsequent stores repeat that address expression plus a displacement.
    // One immutable code page and one ordinary RW page bound the operation.
    bool stream_stores(uint64_t pc) {
        const unsigned available = 4096 - pc % 4096;
        if (available < 9 || !shared_memory) return false;
        const auto* op = shared_memory->text(pc);
        if (!op || op[0] != 0xc5 || (op[1] & 0x7f) != 0x7c || op[2] != 0x2b ||
            op[3] >= 0x40 || !executor->primary_execution() || retire || retirement_depth ||
            gpu_failure || shared_memory->has_gpu_fences()) return false;
        const bool sib = (op[3] & 7) == 4;
        const unsigned base = (sib ? op[4] : op[3]) & 7;
        if (base == 5) return false; // RIP-relative or no base
        const unsigned prefix = 4 + sib;
        // Keep the deadline-poll instruction and all stop addresses in
        // the ordinary dispatcher. Never include the following SFENCE.
        const auto cap = std::min<uint64_t>(32, (remaining - 1) & 1023);
        unsigned count = 1, length = prefix;
        while (count < cap && length + prefix + 1 <= available) {
            const auto* next = op + length;
            if (next[0] != 0xc5 || next[1] != op[1] || next[2] != 0x2b ||
                (next[3] & 63) != op[3] || (sib && next[4] != op[4])) break;
            const unsigned mod = next[3] >> 6;
            const unsigned disp = mod == 1 ? 1 : 4;
            if ((mod != 1 && mod != 2) || length + prefix + disp > available) break;
            int32_t offset = static_cast<int8_t>(next[prefix]);
            if (disp == 4) std::memcpy(&offset, next + prefix, 4);
            if (offset != int32_t(count * 32)) break;
            length += prefix + disp;
            ++count;
        }
        if (count < 2 || pc > UINT64_MAX - length || checkpoint - pc < length ||
            service_stop - pc < length) return false;
        constexpr int regs[]{UC_X86_REG_RAX, UC_X86_REG_RCX, UC_X86_REG_RDX, UC_X86_REG_RBX,
                             UC_X86_REG_RSP, UC_X86_REG_RBP, UC_X86_REG_RSI, UC_X86_REG_RDI};
        auto* uc = engine.get();
        uint64_t address{};
        check(uc_reg_read(uc, regs[base], &address));
        if (sib && ((op[4] >> 3) & 7) != 4) {
            uint64_t index{};
            check(uc_reg_read(uc, regs[(op[4] >> 3) & 7], &index));
            address += index << (op[4] >> 6);
        }
        const unsigned size = count * 32;
        if (address % 32 || size > 4096 - address % 4096 ||
            !checked.ordinary_data(address, size, true) || !shared_memory->lookup(address, size, 6)) return false;
        const int source = ((op[3] >> 3) & 7) | ((~op[1] & 128) >> 4);
        std::array<uint8_t, 1024> bytes;
        check(uc_reg_read(uc, UC_X86_REG_YMM0 + source, bytes.data()));
        for (unsigned i = 32; i < size; i += 32) std::memcpy(bytes.data() + i, bytes.data(), 32);
        if (std::atomic_ref(cancelled).load(std::memory_order_relaxed) ||
            checked.write(address, std::span(bytes).first(size)) != CopyResult::ok) return false;
        const auto next = pc + length;
        check(uc_reg_write(uc, UC_X86_REG_RIP, &next));
        remaining -= count;
        mark_started();
        return true;
    }
#endif

    // Both adapters own saved uc_contexts for runtime interoperability.
    // Select the primary dispatcher once at the quantum boundary.
    template<bool PrimaryFex>
    Exit run_quantum(unsigned thread, uint64_t budget, Clock::time_point limit, uint64_t stop,
                     [[maybe_unused]] arm_native::ScalarRun* scalar = nullptr) {
        if (gpu_failure) std::rethrow_exception(gpu_failure);
        auto& t = threads.at(thread);
#ifdef PS5_NATIVE_SCOPED_RET
        // Rotation leaves the offer on its own guest thread. Consume it
        // before any early return, on the host selected by the scheduler.
        const auto caller = std::exchange(t.caller, 0);
#endif
        auto* context = t.saved.get();
#ifdef PS5_ARM_WORKER_SHADOW
        const bool resume_shadow = worker_bank && std::exchange(t.shadow_valid, false);
        const bool restoring = resident != context;
#endif
        load_context(context);
#ifdef PS5_ARM_SERVICE_RESUME
        // Consume before any budget, stop, cancellation or deadline exit.
        // A context change above has already invalidated both handoffs.
        auto continuation = checked_controls;
        clear_controls();
#endif
#ifdef PS5_ARM_WORKER_SHADOW
        // A paused setter invalidates the prior snapshot, but the active
        // checked and lazy banks must still agree on their common slots.
        if (resume_shadow || (worker_bank && executor->worker_pending())) {
            arm_native::WorkerBank current;
            if (!executor->worker_bank(engine.get(), current, shadow_stats)) ++shadow_stats.unavailable;
            else if (resume_shadow) {
                ++shadow_stats.resumes;
                shadow_stats.restores += restoring;
                shadow_stats.mismatches += current != *worker_bank;
            }
        }
#endif
        remaining = budget;
        if (std::atomic_ref(cancelled).load()) return {Reason::cancelled, state(), "cancelled"};
        if (deadline_expired(limit)) return {Reason::cancelled, state(), "deadline"};
        if (!budget) return {Reason::budget, state(), {}};
#ifdef PS5_FEXCORE
        if constexpr (PrimaryFex) {
            exits_seen = 0;
            mixed_loop = false;
        }
        if (PrimaryFex && executor->prepare(cancelled, limit)) {
            if (std::atomic_ref(cancelled).load()) return {Reason::cancelled, state(), "cancelled"};
            if (deadline_expired(limit)) return {Reason::cancelled, state(), "deadline"};
        }
#endif
#ifdef PS5_NATIVE_SCOPED_RET
        // Scoped execution has no stop at the caller. The validator debits
        // remaining once on success. Restore the ordinary checkpoint below
        // and execute the rest of this same quantum.
        if (caller && !stop && (!scalar || scalar->calls.scoped) && budget > 1 && !fence_host &&
            t.service_epoch == shared_memory->text_epoch() &&
            (!retire || shared_memory->has_gpu_fences()) &&
            checked_service_ret(thread, budget, limit, caller, t.resumed_service, t.service_rsp, true))
            executor->record_scoped_return();
#endif
        executing = true;
        deadline = limit;
        checkpoint = stop;
        service_stop = t.service_stop;
        t.at_service = false;
        reason = Reason::stopped;
        fault_address.reset();
        save_tail(0);
        rejected_tail_write = false;
        detail = "";
        uc_err result;
        std::optional<uint64_t> retry_pc;
        for (;;) {
            instruction_pc = UINT64_MAX;
#ifdef UC_X86_CHECKED_INT3_EXIT
            int3_exit = 0;
#endif
#ifdef PS5_FEXCORE
            if (PrimaryFex && mixed_loop) {
                const auto before = remaining;
                const auto start = time_fallback ? Clock::now() : Clock::time_point{};
                result = resume_execution(retry_pc);
#ifdef PS5_ARM_CALL_AUDIT
                call_audit::reference(UINT64_MAX, before - remaining);
#endif
                executor->record_fallback(before - remaining, time_fallback ?
                    std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count() : 0);
            } else if constexpr (PrimaryFex) {
                FexExecutor::Run run{0, remaining, checkpoint, service_stop, cancelled, deadline,
                                     bool(retire), exits_seen == 0};
                FexExecutor::Boundary boundary;
#ifdef PS5_ARM_NATIVE_HEADER
                run.resumed_service = std::exchange(t.resumed_service, 0);
                if (admitted) {
#ifdef PS5_ARM_SERVICE_RESUME
                    if (scalar && run.primary &&
                        !service_stop && resident_owner(thread) &&
                        uc_reg_read(engine.get(), UC_X86_REG_FS_BASE, &scalar->fs) == UC_ERR_OK)
                        run.scalar = scalar;
#else
                    FexExecutor::Controls continuation{};
#endif
                    boundary = executor->run_native(engine.get(), run, continuation);
                } else
#endif
#ifdef PS5_ARM_SERVICE_RESUME
                    boundary = executor->dispatch(engine.get(), run, continuation);
                if (boundary == FexExecutor::Boundary::service) offered_controls = continuation;
#else
#ifdef PS5_ARM_COLD_OWNER
                if (scalar && admitted && deadline == Clock::time_point::max() && run.primary &&
                    !service_stop && uc_reg_read(engine.get(), UC_X86_REG_FS_BASE, &scalar->fs) == UC_ERR_OK)
                    run.scalar = scalar;
#endif
                    boundary = executor->dispatch(engine.get(), run);
#endif
#if defined(PS5_ARM_SERVICE_RESUME) || defined(PS5_ARM_COLD_OWNER)
                if (run.scalar && run.scalar->closed) mark_started();
                if (boundary == FexExecutor::Boundary::stop && run.scalar && run.scalar->calls.pending_ret)
                    checkpoint = run.pc; // C3 remains the next instruction after a completed helper.
#endif
                if (exits_seen && reenter && boundary == FexExecutor::Boundary::fallback)
                    executor->observe_reentry(reentry_pc, remaining - run.remaining);
                if (remaining != run.remaining) mark_started();
                remaining = run.remaining;
                using B = FexExecutor::Boundary;
                if (boundary != B::fallback) {
                    result = UC_ERR_OK;
                    if (boundary == B::service) {
                        reason = Reason::service;
                        detail = "int3";
                        instruction_pc = run.pc - 1;
                    } else if (boundary == B::budget) reason = Reason::budget;
                    else if (boundary != B::stop) {
                        reason = Reason::cancelled;
                        detail = "cancelled";
                    }
                    break;
                }
                // A fallback can change TLS or retire a fence. Never reuse
                // this admission on a later reentry into the same quantum.
                scalar = nullptr;
                // Includes retained entries and declines before any instruction retired.
                if (lazy) lazy->materialize(engine.get());
                using Policy = FexExecutor::Policy;
                auto policy = Policy::normal;
                if (!single_fallback) {
                    // Profitable loops still obey the hard handoff limit.
                    if (!run.profitable_reentry)
                        for (unsigned i = 0; i < exits_seen; ++i)
                            if (recent_exits[i] == run.pc) mixed_loop = true;
                    recent_exits[exits_seen++] = run.pc;
                    policy = mixed_loop ? Policy::repeat_pc :
                        exits_seen == recent_exits.size() ? Policy::exit_limit : Policy::normal;
                    mixed_loop = policy != Policy::normal || run.decline == FexExecutor::Decline::profit;
                }
                executor->select_fallback(run.decline, policy);
                fallback_start = remaining;
                reenter = false;
                const auto start = time_fallback ? Clock::now() : Clock::time_point{};
#ifndef PS5_FEX_REPLAY
                if (run.decline == FexExecutor::Decline::unsupported_vex && single_fallback &&
                    remaining > 2 && stream_stores(run.pc)) {
#ifdef PS5_ARM_CALL_AUDIT
                    call_audit::reference(UINT64_MAX, fallback_start - remaining);
#endif
                    executor->record_fallback(fallback_start - remaining, time_fallback ?
                        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count() : 0);
                    continue;
                }
#endif
                // dispatch has already materialized RIP, including at a
                // rejected preflight. Reuse the current context directly.
                // The existing TCG guard and ordinary hook both stop on
                // zero. Keep the rest of the quantum out of reach of batch
                // helpers without installing a second Unicorn count hook.
                const auto reserved = single_fallback && remaining ? remaining - 1 : 0;
                remaining -= reserved;
                result = resume_execution(std::nullopt);
                remaining += reserved;
#ifdef PS5_ARM_CALL_AUDIT
                if (call_audit::trace && call_audit::trace->active()) {
                    const auto count = fallback_start - remaining;
                    uint64_t next{};
                    uint8_t opcode{};
                    const bool known = count == 1 && single_fallback && result == UC_ERR_OK &&
                        uc_reg_read(engine.get(), UC_X86_REG_RIP, &next) == UC_ERR_OK &&
                        uc_mem_read(engine.get(), run.pc, &opcode, 1) == UC_ERR_OK;
                    call_audit::reference(known ? run.pc : UINT64_MAX, count, next, opcode);
                }
#endif
                executor->record_fallback(fallback_start - remaining, time_fallback ?
                    std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count() : 0);
                if (gpu_failure) std::rethrow_exception(gpu_failure);
                if (reserved && remaining == reserved && result == UC_ERR_OK && reason == Reason::budget) {
                    // Only a consumed slice can restart the dispatcher.
                    // REP and loop backedges may legitimately repeat RIP.
                    reason = Reason::stopped;
                    continue;
                }
                if (reenter && result == UC_ERR_OK) continue;
            } else
#endif
            result = resume_execution(retry_pc);
            if (gpu_failure) std::rethrow_exception(gpu_failure);
#ifdef UC_X86_CHECKED_INT3_EXIT
            if (int3_exit && result == UC_ERR_OK) classify_interrupt(engine.get(), 3);
#endif
            if (result != UC_ERR_INSN_INVALID || reason != Reason::stopped) break;
            uint64_t pc{};
            check(uc_reg_read(engine.get(), UC_X86_REG_RIP, &pc));
            // Some invalid translations never reach UC_HOOK_CODE. Charge
            // exactly one instruction and honor the same stop precedence.
            if (at_stop(pc)) { result = UC_ERR_OK; break; }
            if (instruction_pc != pc) {
                if (!remaining) { reason = Reason::budget; result = UC_ERR_OK; break; }
#ifdef PS5_FEXCORE
                // The following translation may fail before its first hook.
                // If our slice was spent, offer that new PC to FEX before
                // charging or correcting a second instruction.
                if constexpr (PrimaryFex)
                    if (single_fallback && remaining < fallback_start) continue;
#endif
                --remaining;
#ifdef PS5_FEXCORE
                if constexpr (PrimaryFex) executor->charge_invalid();
#endif
                instruction_pc = pc;
                mark_started();
            }
            if (std::atomic_ref(cancelled).load() || deadline_expired(deadline)) {
                reason = Reason::cancelled;
                detail = std::atomic_ref(cancelled).load() ? "cancelled" : "deadline";
                result = UC_ERR_OK;
                break;
            }
            Emulation guest(checked);
            auto step = x87::checked_step(engine.get(), checked, pc, 0);
            if (!step.next && !step.detail)
                step = vector_step(engine.get(), checked, pc, 0, resident_dispatch, scoped_vdivss);
            if (!step.next && !step.detail) step = bmi_step(engine.get(), checked, pc);
            if (!step.next && !step.detail) step = cache_step(engine.get(), checked, pc);
            if (!step.next) {
                if (step.detail && std::string_view(step.detail) != "invalid_instruction") {
                    step = tail_fault(step);
                    fault_address = step.fault;
                    reason = Reason::fault;
                    detail = step.detail;
                    result = UC_ERR_OK;
                }
                break;
            }
            retry_pc = step.next;
            check(uc_reg_write(engine.get(), UC_X86_REG_RIP, &step.next));
        }
        // A fetch fault can precede the next instruction hook. In that case
        // the saved bytes belong to a store that already completed.
        if (saved_tail() && (rejected_tail_write || result == UC_ERR_WRITE_UNMAPPED ||
                            result == UC_ERR_WRITE_PROT))
            write(saved_end - saved_tail(), std::span(saved).first(saved_tail()));
        if (resident != context) check(uc_context_save(engine.get(), context));
        executing = false;
        const auto regs = state();
#ifdef PS5_TEST_DEADLINE_POLLS
        check(uc_reg_read(engine.get(), UC_X86_REG_EFLAGS, &observed_flags));
#endif
        switch (result) {
        case UC_ERR_OK: break;
        case UC_ERR_READ_UNMAPPED:
            return {Reason::fault, regs, fault_address && checked.device_page(*fault_address) ? "read_protected" : "read_unmapped", 0, fault_address};
        case UC_ERR_WRITE_UNMAPPED:
            return {Reason::fault, regs, fault_address && checked.device_page(*fault_address) ? "write_protected" : "write_unmapped", 0, fault_address};
        case UC_ERR_FETCH_UNMAPPED:
            return {Reason::fault, regs, fault_address && checked.device_page(*fault_address) ? "execute_protected" : "execute_unmapped", 0, fault_address};
        case UC_ERR_READ_PROT: return {Reason::fault, regs, "read_protected", 0, fault_address};
        case UC_ERR_WRITE_PROT: return {Reason::fault, regs, "write_protected", 0, fault_address};
        case UC_ERR_FETCH_PROT: return {Reason::fault, regs, "execute_protected", 0, fault_address};
        case UC_ERR_INSN_INVALID: return {Reason::fault, regs, "invalid_instruction"};
        default: return {Reason::fault, regs, uc_strerror(result)};
        }
        if (reason == Reason::stopped && !at_stop(regs.rip))
            return {Reason::fault, regs, "unexpected_halt"};
#ifdef PS5_ARM_NATIVE_HEADER
        if constexpr (PrimaryFex) {
            t.resumed_service = reason == Reason::service && std::string_view(detail) == "int3" ? regs.rip : 0;
#ifdef PS5_NATIVE_SCOPED_RET
            t.owner_pending = reason == Reason::budget && !stop && !scalar && !t.service_stop;
            if (t.resumed_service || t.owner_pending) {
                t.service_epoch = shared_memory->text_epoch();
                t.service_rsp = regs.rsp;
            }
#endif
        }
#endif
        t.at_service = reason == Reason::stopped && regs.rip == service_stop;
        return {reason, regs, detail,
                reason == Reason::service || reason == Reason::fault ? instruction_pc : 0, fault_address};
    }

    void enable_batches(rosetta::Backend backend) {
        if (worker && worker->native() != (backend == rosetta::Backend::arm64))
            throw std::logic_error("conflicting_batch_backends");
        if (!worker) worker = std::make_unique<rosetta::Worker>(backend);
        enable_loop_batching();
    }

    void enable_loop_batching() { batch_complement_copy = true; }

    void set_scoped_tsc(void* context, uint64_t (*read)(void*)) {
        if (read) {
            if (began_execution()) throw std::logic_error("late_scoped_tsc");
            // Publish the reader only after both hooks are installed.
            if (!tsc_hooks[0])
                check(uc_hook_add(engine.get(), &tsc_hooks[0], UC_HOOK_INSN,
                                  reinterpret_cast<void*>(timestamp<false>), this, 1, 0, UC_X86_INS_RDTSC));
            if (!tsc_hooks[1])
                check(uc_hook_add(engine.get(), &tsc_hooks[1], UC_HOOK_INSN,
                                  reinterpret_cast<void*>(timestamp<true>), this, 1, 0, UC_X86_INS_RDTSCP));
        }
        tsc_read = read;
        tsc_context = read ? context : nullptr;
    }

    void enable_scoped_vdivss() {
        if (began_execution()) throw std::logic_error("late_scoped_vdivss");
        scoped_vdivss = true;
    }

    void enable_native_blocks() {
        if (blocks) return;
        checked.enable_decision_cache();
        blocks = std::make_unique<native_blocks::Cache>();
#ifdef PS5_NATIVE_CHECKED_GUARD
        if (eligible) {
            check(uc_ctl_flush_tb(engine.get()));
            eligible = block_guard_eligible;
        }
#endif
    }
    NativeBlockStats block_stats() const {
        return blocks ? NativeBlockStats{blocks->iterations, blocks->bytes, blocks->plain_hits} : NativeBlockStats{};
    }
    unsigned memory_guard_count() const {
#ifdef UC_X86_MEMORY_GLOBALS
        return memory_guards;
#else
        return 0;
#endif
    }
    unsigned translated_span_edges() const {
#ifdef UC_X86_CHECKED_SPANS
        return span_edges;
#else
        return 0;
#endif
    }
    void profile_frame(uint64_t sequence) override {
#ifdef PS5_NATIVE_CHECKED_RET
        if (!ret_diagnostics) return;
        for (auto& [reason, count] : ret_declines) {
            if (count) std::fprintf(stderr, "RET_DECLINE %llu %.*s %llu\n",
                                    sequence, int(reason.size()), reason.data(), count);
            count = 0;
        }
#else
        (void)sequence;
#endif
    }
    ~CheckedEngine() override {
#ifdef UC_X86_CHECKED_SPANS
        if (register_spans)
            std::fprintf(stderr, "TCG_SPANS edges=%u\n", unsigned(span_edges));
#endif
        if (blocks)
            std::fprintf(stderr, "native_block_iterations=%llu native_string_bytes=%llu plain_instruction_hits=%llu\n",
                         blocks->iterations, blocks->bytes, blocks->plain_hits);
    }

#ifdef PS5_NATIVE_RESIDENT_DISPATCH
    void enable_resident_dispatch() {
        resident_dispatch = true;
#ifdef PS5_FEXCORE
        if (executor && executor->enable_lazy_state()) lazy = executor;
#endif
    }
#endif

    void enable_native_instruction_guard() {
#ifdef PS5_NATIVE_CHECKED_GUARD
        if (eligible) return;
#if defined(UC_X86_PAIRED_STORES) && defined(__aarch64__)
        const char* classic = std::getenv("PS5_CLASSIC_GUARD_STORES");
        pending = !started;
        paired_stores = !classic || std::string_view(classic) != "1";
#ifdef UC_X86_CHECKED_SPANS
        const char* spans = std::getenv("PS5_FEX_TCG_SPANS");
        register_spans = paired_stores && spans && std::string_view(spans) == "1";
#endif
#endif
        eligible = blocks ? block_guard_eligible : native_guard_eligible;
        // Guard slow paths only stop or poll. FEX re-entry occurs on
        // ordinary full hooks, outside the preserved assignment set.
#ifdef UC_X86_CHECKED_REGISTER_REUSE
        if (const char* value = std::getenv("PS5_TCG_REGISTER_REUSE");
            !value || std::string_view(value) != "0") {
#ifdef UC_X86_MEMORY_GLOBALS
            if (const char* mem = std::getenv("PS5_TCG_MEMORY_REUSE");
                mem && std::string_view(mem) == "1") {
                preserves_memory_globals = [](CheckedInstructionState* state, uint64_t pc,
                                              const uint8_t* bytes, size_t size) {
                    // Called only after the ordinary guard excludes substitutions.
                    // Admit decoded integer r/m forms without LOCK, segment or
                    // REP prefixes. The memory operation retains its own normal
                    // TLB, protection, fault and callback barriers.
                    const auto prefix = (bytes[0] & 0xf0) == 0x40 ? 1u : 0u;
                    if (size < prefix + 2 || bytes[prefix + 1] >= 0xc0) return false;
                    switch (bytes[prefix]) {
                    case 0x01: case 0x03: case 0x09: case 0x0b:
                    case 0x21: case 0x23: case 0x29: case 0x2b:
                    case 0x31: case 0x33: case 0x39: case 0x3b:
                    case 0x63: case 0x80: case 0x81: case 0x83:
                    case 0x84: case 0x85: case 0x88: case 0x89:
                    case 0x8a: case 0x8b: case 0xc6: case 0xc7:
                        return static_cast<CheckedEngine*>(state)->checked.immutable_exec_range(pc, size);
                    default: return false;
                    }
                };
            }
#endif
            preserves_globals = [](CheckedInstructionState* state, uint64_t pc,
                                    const uint8_t* bytes, size_t size) {
                bool spans = false;
#ifdef UC_X86_CHECKED_SPANS
                spans = state->register_spans;
#endif
                return register_instruction(bytes, size, spans) &&
                       static_cast<CheckedEngine*>(state)->checked.immutable_exec_range(pc, size);
            };
        }
#endif
#ifdef PS5_NATIVE_RESIDENT_DISPATCH
        // Stops are checked in the adapter. An empty Unicorn exit set avoids
        // invalidating and resolving a dummy exit address after every run.
        check(uc_ctl_exits_enable(engine.get()));
#ifdef UC_X86_CHECKED_INT3_EXIT
        direct_int3 = 1;
#endif
#endif
        check(uc_ctl_flush_tb(engine.get()));
#ifdef UC_X86_PAIRED_STORES
        check(uc_x86_set_checked_guard_v3(engine.get(), this));
#else
        check(uc_x86_set_checked_guard(engine.get(), this));
#endif
#ifdef PS5_NATIVE_RESIDENT_DISPATCH
#ifdef UC_X86_OWNED_CODE_RAM
        uc_x86_enable_owned_code_ram(engine.get());
#endif
#ifdef PS5_ARM_NATIVE_HEADER
        // Static owners activate both banks at admission, even if the
        // instruction guard is installed earlier or later.
        if (require_admission) return;
#endif
        enable_resident_dispatch();
#endif
#endif
    }

    bool began_execution() const override {
#ifdef UC_X86_PAIRED_STORES
        if (paired_stores) return !pending;
#endif
        return started;
    }
    void cancel() override { std::atomic_ref(cancelled).store(1); }

#ifdef PS5_ARM_OWNER
    bool prepare_arm_session(Clock::time_point limit) {
        if (!use_hosts || began_execution()) return false;
        admitted = false;
#ifdef PS5_ARM_NATIVE_FIXTURE
        if (std::getenv("PS5_EXPERIMENT_ARM_WORKER_FENCES") && !worker_fences) return false;
#endif
        preparation_started = true;
#ifdef PS5_ARM_COLD_OWNER
        if (!executor->cold_active() || std::atomic_ref(cancelled).load(std::memory_order_relaxed) ||
            deadline_expired(limit)) return false;
#else
        if (!executor->prepare_arm_session(cancelled, limit)) return false;
#ifdef PS5_NATIVE_RESIDENT_DISPATCH
        if (require_admission) enable_resident_dispatch();
#endif
#endif
#ifdef PS5_ARM_NATIVE_FIXTURE
        worker_fences = true;
#endif
        admitted = true;
        return true;
    }
    bool resident_thread(unsigned thread) const {
        return resident && thread < threads.size() && resident == threads[thread].saved.get();
    }
#ifdef PS5_ARM_NATIVE_HEADER
    // Only the paused owner can prove that removing intermediate trampoline
    // writes and guest loads cannot publish or observe asynchronous work.
    std::optional<uint32_t> bsearch_flags(unsigned thread, const Registers& r, uint64_t stub,
                                          size_t stub_size, size_t body_size) const {
        if (executing || !resident_thread(thread) || !shared_memory || retire || retirement_depth ||
            retained || gpu_failure || uma_reads || shared_memory->has_gpu_fences() ||
            shared_memory->has_gpu_aliases() || !checked.immutable_exec_range(stub, stub_size) ||
            !checked.immutable_exec_range(r.r8, body_size) ||
            !checked.ordinary_data(r.rsp - 32, 40, true) ||
            !checked.ordinary_data(r.rdi, 4, false) ||
            !checked.ordinary_data(r.rsi, r.rdx * r.rcx, false)) return {};
        uint32_t flags{};
        read_register(resident, UC_X86_REG_EFLAGS, &flags);
        if (flags & 0x50100) return {}; // single step, resume or alignment checking
        // Final ADD RSP,24 restores the positive, 8 mod 16 entry SP.
        // Neither carry, signed overflow nor a low-nibble carry is possible.
        return (flags & ~0x8d5u) | (__builtin_parity(unsigned(r.rsp & 255)) ? 0u : 4u);
    }
    void finish_bsearch(unsigned thread, uint64_t last, uint32_t flags) {
        auto* context = threads.at(thread).saved.get();
        write_register(context, UC_X86_REG_RSI, &last);
        write_register(context, UC_X86_REG_EFLAGS, &flags);
    }
    arm_native::CallbackProof callback(arm_native::CallbackTarget target) const {
        if (!admitted || !require_admission) return {};
        return executor->callback(target);
    }
#endif
    bool arm_session_active() const {
        return admitted;
    }
#endif

protected:
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
    void enable_host_spans() {
        if (!use_hosts) return;
#ifdef PS5_ARM_NATIVE_FIXTURE
        const auto* option = std::getenv("PS5_EXPERIMENT_ARM_HOST_SPANS");
        const std::string_view mode = option ? option : "";
        if (mode != "pages") {
            if (mode == "1") checked.host_spans = this;
            return;
        }
#endif
        checked.span_pages = std::make_unique<CheckedMemory::GrantPages>();
        checked.host_spans = this;
    }
#ifdef PS5_ARM_HOST_SPAN_STATS
    void report_host_spans(uint64_t sequence) {
        checked.span_stats.flush(sequence, checked.span_pages ? 2u : checked.host_spans ? 1u : 0u);
    }
#endif
#ifdef PS5_ARM_NATIVE_READ_STATS
    uint64_t host_span_hits() const { return checked.span_stats.count(); }
    uint64_t host_span_writes() const { return checked.span_stats.writes; }
#endif
#endif
#ifdef PS5_ARM_OWNER
    bool service_read_ready(uint64_t address, size_t size) const {
        return !gpu_failure && !pending_access(address, size);
    }
    bool worker_gpu_pending() const { return bool(retire); }
#ifdef PS5_ARM_WORKER_SHADOW
    // A paused service can change the register image. An owner-routed
    // quantum, reset or host release also breaks the observation chain.
    void discard_shadow(unsigned thread) {
        if (shadow_enabled && thread < threads.size()) threads[thread].shadow_valid = false;
    }
    void save_shadow(unsigned thread, const Registers& result) {
        if (!executor->worker_bank(engine.get(), *worker_bank, shadow_stats)) {
            ++shadow_stats.unavailable;
            return;
        }
        ++shadow_stats.snapshots;
        shadow_stats.pending += executor->worker_pending();
        shadow_stats.mismatches += !worker_bank->matches(result);
        threads[thread].shadow_valid = true;
    }
#endif
#if defined(PS5_ARM_SERVICE_PROBE) || defined(PS5_ARM_SERVICE_RESUME)
    bool resident_owner(unsigned thread) const {
        return !gpu_failure && !fence_host && lazy && resident_thread(thread);
    }
#endif
#ifdef PS5_ARM_SERVICE_PROBE
    bool service_controls(uint32_t& flags, uint32_t& mxcsr) const {
        // Register-only queries on the matched resident. No guest memory
        // access, vector materialization, callback or deadline check.
        constexpr int ids[]{UC_X86_REG_EFLAGS, UC_X86_REG_MXCSR};
        void* values[]{&flags, &mxcsr};
        return uc_reg_read_batch(engine.get(), ids, values, 2) == UC_ERR_OK;
    }
#endif
    // Loader writes before the first context skip executor invalidation.
    // A checked read under this predicate cannot retire a GPU callback.
    bool service_text_ready() const { return !threads.empty() && !retire && !gpu_failure; }
    bool checked_service_text(uint64_t pc, std::span<uint8_t> bytes) {
        return service_text_ready() && checked.immutable_exec_range(pc, bytes.size()) &&
               checked.read(pc, bytes) == CopyResult::ok;
    }
#endif
public:
    void unmap_data(uint64_t address, uint64_t size) override {
        unmap(address, size, false);
    }
    void unmap_module_segment(uint64_t address, uint64_t size) override {
        if (executing) throw std::logic_error("module_unmap_during_execution");
        unmap(address, size, true);
    }

private:
    void unmap(uint64_t address, uint64_t size, bool module) {
        if (retirement_depth) throw std::logic_error("unmap_during_retirement");
        join_gpu("mapping");
        auto& layout = checked.mappings;
        const auto region = layout.upper_bound(address);
        if (!size || address % 4096 || region == layout.end() ||
            region->second.start > address || size > region->first - address)
            throw std::invalid_argument(module ? "invalid_module_unmap" : "invalid_data_unmap");
        const auto original = region->second;
        if (module) {
            if (original.start != address || region->first != address + size || original.gpu ||
                (size % 4096 && !is_tail(address, region->first)) ||
                ((original.flags & 3) != 1 && original.flags != 4 && original.flags != 6))
                throw std::invalid_argument("invalid_module_unmap");
        } else if (size % 4096 ||
                   (original.gpu != CheckedMemory::gpu_only && !checked.ordinary_data(address, size, false)) ||
                   (original.gpu && (address | size) % (16 * 1024))) {
            // GPU-visible fragments must remain aligned for protect_data
            // during checkpoint restoration. Never detach code as data.
            throw std::invalid_argument("invalid_data_unmap");
        }

        // Prepare both surviving records before changing the backend. The
        // checkpoint visitor serializes this same exclusive-end map.
        const auto end = address + size;
        decltype(checked.mappings) fragments;
        if (original.start < address) fragments.emplace(address, original);
        if (end < region->first)
            fragments.emplace(region->first, CheckedMemory::Mapping{end, original.flags, original.gpu,
                original.device ? original.device+(end-original.start) : nullptr});
        auto detach = [&] {
            if (!original.device) check(uc_mem_unmap(engine.get(), address, size));
        };
        // Flush while the backing is live. A cached branch to unloaded
        // code must fault even before a replacement image is installed.
        check(uc_ctl_flush_tlb(engine.get()));
        check(uc_ctl_flush_tb(engine.get()));
        if (size % 4096) {
            // A partial mapping owns its whole private page and access hook.
            const auto tail = tails.find(address);
            check(uc_mem_unmap(engine.get(), address, 4096));
            check(uc_hook_del(engine.get(), tail->second.hook));
            tails.erase(tail);
        } else
#ifdef PS5_FEXCORE
        if (shared_memory) {
            if (original.flags & 1) invalidate_initial_admission();
            if (executor) {
                if (original.flags & 1) executor->invalidate(address, size);
                else executor->invalidate_jump_pages();
            }
            if (module) shared_memory->unmap_module_segment(address, size, detach);
            else shared_memory->unmap_data(address, size, detach);
        } else
#endif
        {
            detach();
        }
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
        checked.clear_grants();
#endif
        layout.erase(region);
        layout.merge(fragments);
        if (uma_reads) uma_reads->access(address, size, true);
#ifdef PS5_ARM_SERVICE_PROBE
        // Discard operands observed before this change to the guest map.
        ++service_mutations;
#endif
        checked.invalidate_text();
    }
};

#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
// Called only after all enabled lanes passed preflight. Retire one
// overlapping publication and let the caller restart the whole preflight.
bool CheckedMemory::publish_masked_store(uint64_t address, size_t length, unsigned stride, auto enabled) const {
    if (!host_spans || !host_spans->retire) return false;
    for (unsigned offset = 0; offset < length; offset += stride) {
        if (enabled(offset) && host_spans->pending_access(address + offset, stride, true)) {
            host_spans->join_gpu("guest_write");
            return true;
        }
    }
    return false;
}

// The guest has already passed a full-width preflight. A publication may
// revoke any part of the span or install another overlapping publication.
// Check the entire store again after each callback, before any byte changes.
CopyResult CheckedMemory::prepare_guest_store(uint64_t address, size_t size) const {
    while (host_spans->gpu_failure || host_spans->pending_access(address, size, true)) {
        host_spans->join_gpu(emulating ? "guest_write" : "host_write");
        const auto status = probe_write(address, size);
        if (status != CopyResult::ok) return status;
    }
    return CopyResult::ok;
}
#endif

#ifdef PS5_FEXCORE
#if defined(__aarch64__) && defined(__ARM_NEON)
bool snapshot_is_zero(const uint8_t* live, size_t n) {
    // Independent accumulators amortize horizontal reductions, with a
    // bounded early exit on changed images and no vector load past the end.
    while (n >= 128) {
        const size_t bytes = std::min<size_t>(4096, n / 128 * 128);
        std::array<uint8x16_t, 8> lanes{};
        for (size_t i = 0; i < bytes; i += 128)
            for (size_t j = 0; j < lanes.size(); ++j)
                lanes[j] = vorrq_u8(lanes[j], vld1q_u8(live + i + j * 16));
        const auto lo = vorrq_u8(vorrq_u8(lanes[0], lanes[1]), vorrq_u8(lanes[2], lanes[3]));
        const auto hi = vorrq_u8(vorrq_u8(lanes[4], lanes[5]), vorrq_u8(lanes[6], lanes[7]));
        if (vmaxvq_u8(vorrq_u8(lo, hi))) return false;
        live += bytes;
        n -= bytes;
    }
    return std::all_of(live, live + n, [](uint8_t b) { return b == 0; });
}
#endif

std::optional<bool> CheckedMemory::compare_snapshot(uint64_t address, std::span<const uint8_t> expected) {
    auto& owner = static_cast<CheckedEngine&>(engine);
    const size_t n = expected.size();
    // Only one complete shared, non-executable RW allocation. Decline
    // before any retirement or tail hook and never cache a backing pointer.
    if (!owner.shared_memory || owner.retire || owner.gpu_failure || owner.shared_memory->has_gpu_fences() ||
        !n || n > UINT64_MAX - address || !ordinary_data(address, n, true) ||
        validate(address, n, 4) != CopyResult::ok || probe_write(address, n) != CopyResult::ok ||
        !gpu_readable(address, n, true))
        return std::nullopt;
    const auto* live = owner.shared_memory->host_lookup(address, n, 6);
    if (!live) return std::nullopt;
#if defined(__aarch64__) && defined(__ARM_NEON)
    const auto zeros = zero_snapshot();
    if (expected.data() == zeros.data() && n <= zeros.size()) return snapshot_is_zero(live, n);
#endif
    return std::memcmp(live, expected.data(), n) == 0;
}

std::optional<size_t> CheckedMemory::scan_zero(uint64_t address, size_t limit) {
    auto& owner = static_cast<CheckedEngine&>(engine);
    // Decline before any possible fence callback. Ordinary byte reads then
    // synchronize only when the scan actually reaches a pending write.
    if (!owner.shared_memory || owner.retire || owner.gpu_failure || limit > UINT64_MAX - address)
        return std::nullopt;
    size_t offset = 0;
    while (offset < limit) {
        const auto at = address + offset;
        const auto count = std::min<size_t>(limit - offset, page_size - at % page_size);
        if (validate(at, count, 4) != CopyResult::ok) return std::nullopt;
        // Whole readable, non-executable backing only. Volatile byte loads
        // keep vectorization and libc lookahead from fetching past NUL.
        const volatile auto* src = owner.shared_memory->ordinary_read(at, count);
        if (!src) return std::nullopt;
        for (size_t i = 0; i < count; ++i)
            if (!src[i]) return offset + i;
        offset += count;
    }
    return limit;
}
#endif

void CheckedMemory::synchronize_fill(uint64_t address, size_t size) {
    static_cast<CheckedEngine&>(engine).synchronize(address, size, true, emulating);
}

void CheckedMemory::observe_operand(uint64_t address, uint64_t size) {
    auto& owner = static_cast<CheckedEngine&>(engine);
    if (owner.uma_reads && !owner.retirement_depth)
        owner.uma_reads->access(address, size, false);
}

CopyResult CheckedMemory::write(uint64_t address, std::span<const uint8_t> bytes) {
    auto status = probe_write(address, bytes.size());
    if (status != CopyResult::ok || bytes.empty()) return status;
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
    if (host_spans) {
#ifdef PS5_ARM_SERVICE_PROBE
        ++host_spans->service_mutations;
#endif
        status = prepare_guest_store(address, bytes.size());
        if (status == CopyResult::ok) host_spans->write_synchronized(address, bytes);
        return status;
    }
#endif
    engine.write(address, bytes);
    return CopyResult::ok;
}

#include "unicorn_checkpoint.inc"

class PreparationEngine final : public CheckedEngine {
public:
    Exit run(unsigned, uint64_t, Clock::time_point, uint64_t) override {
        throw std::logic_error("preparation_only");
    }
    std::optional<Exit> try_checked_service_ret(
            unsigned, uint64_t, Clock::time_point, uint64_t, const Exit&) override {
        return std::nullopt;
    }
};

class Unicorn final : public CheckedEngine {
public:
    using CheckedEngine::CheckedEngine;
    Exit run(unsigned thread, uint64_t budget, Clock::time_point limit, uint64_t stop) override {
        return run_quantum<false>(thread, budget, limit, stop);
    }
};

#ifdef PS5_FEXCORE
// The backing must outlive uc_close. Keep one architectural context per
// guest thread and one scratch FEX frame per single-owner engine.
struct Backing { FexMemory pages; };
#ifdef PS5_FEX_REPLAY
#include "fex_replay.hpp"
#endif
class FexEngine final : private Backing, public CheckedEngine
#ifdef PS5_ARM_OWNER
                      , public NativeServiceText
#endif
{
    FexExecutor native;
#ifdef PS5_ARM_OWNER
    bool paused_at_service{};
    unsigned first_child{UINT_MAX};
    std::map<unsigned, std::unique_ptr<arm_native::Worker>> hosts;
    arm_native::Stats stats{};
#ifdef PS5_ARM_SERVICE_PROBE
    struct Observation {
        enum Phase { idle, reading, ready, committed } phase{};
        Registers paused{};
        Continuation pre{};
        unsigned thread{}, reads{};
        uint64_t mutations{}, ret{};
        uint32_t flags{}, mxcsr{};
        struct Operand { uint64_t address, value; size_t size; } operands[3]{};
        FexExecutor::ServiceBank bank{};

        bool same_trap(const Exit& trap) const {
            return trap.reason == Reason::service && trap.detail == "int3" && !trap.fault_address &&
                   trap.trap_pc && paused.rip && trap.trap_pc == paused.rip - 1 &&
                   !std::memcmp(&paused, &trap.state, sizeof(paused));
        }
        bool same_return(const Exit& exit) const {
            auto expected = paused;
            expected.rsp += 8;
            expected.rip = ret;
            return exit.reason == Reason::stopped && !exit.trap_pc && !exit.fault_address &&
                   exit.detail.empty() && !std::memcmp(&expected, &exit.state, sizeof(expected));
        }
        void record(uint64_t address, std::span<const uint8_t> bytes) {
            if (phase != reading) return;
            if (reads >= 3) { phase = idle; return; }
            auto& op = operands[reads++];
            op = {address, 0, bytes.size()};
            std::memcpy(&op.value, bytes.data(), bytes.size());
        }
    };
    mutable Observation observation;
#endif

    // Retirement may publish through guest memory, but the suspended
    // quantum still owns its context and awaits exactly one reply.
    void reject_fence_reentry() const {
        if (fence_host) [[unlikely]] throw std::logic_error("worker_fence_reentry");
    }
#endif
public:
    void enable_scoped_ss() { native.enable_scoped_ss(); }
    uint64_t reference_paths() const { return native.reference_paths(); }
#ifdef PS5_FEX_REPLAY
    FexReplay replay;
#endif
    void profile_frame(uint64_t sequence) override {
        CheckedEngine::profile_frame(sequence);
#ifdef PS5_ARM_OWNER
        if (use_hosts && time_fallback) {
#ifdef PS5_ARM_HOST_SPAN_STATS
            report_host_spans(sequence);
#endif
            std::fprintf(stderr, "ARM_DEADLINE %llu %llu %llu\n",
                         sequence, checked_deadline_reads, checked_deadline_bypasses);
            checked_deadline_reads = checked_deadline_bypasses = 0;
        }
#endif
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_ARM_NATIVE_READ_STATS)
        if (use_hosts) {
            std::fprintf(stderr, "ARM_TEXT_READS frame=%llu hits=%llu deferred=%llu backend=%llu\n",
                         sequence, text_reads, deferred_text_reads, backend_reads);
            text_reads = deferred_text_reads = backend_reads = 0;
        }
#endif
        native.frame(sequence);
        if (!single_fallback) single_fallback = native.enable_coverage(sequence);
#ifdef PS5_FEX_REPLAY
        replay.boundary(sequence);
#endif
    }
    enum class Mode { native, reference, reference_aot };
    explicit FexEngine(Mode mode) : CheckedEngine(pages), native(pages, mode == Mode::reference_aot)
    {
        executor = &native;
#ifdef PS5_ARM_COLD_OWNER
        use_hosts = native.cold_active();
#elif defined(PS5_ARM_NATIVE_HEADER)
        use_hosts = native.primary_execution();
        enable_host_spans();
#ifdef PS5_ARM_WORKER_SHADOW
        const auto* shadow = std::getenv("PS5_EXPERIMENT_ARM_WORKER_SHADOW");
        shadow_enabled = use_hosts && shadow && std::string_view(shadow) == "1";
#endif
#ifdef PS5_ARM_NATIVE_FIXTURE
        const auto* fences = std::getenv("PS5_EXPERIMENT_ARM_WORKER_FENCES");
        worker_fences = use_hosts && fences && std::string_view(fences) == "1";
#endif
#endif
#ifdef PS5_ARM_OWNER
        require_admission = mode == Mode::native;
        if (require_admission && !use_hosts) throw std::runtime_error("arm_runtime_unavailable");
#endif
#if defined(PS5_ARM_NATIVE_HEADER) && !defined(PS5_ARM_NATIVE_FIXTURE)
        checked_gpu_pages = true;
#else
        const auto* gpu_pages = std::getenv("PS5_FEX_GPU_PAGES");
        checked_gpu_pages = native.primary_execution() && (!gpu_pages || std::string_view(gpu_pages) == "1");
#endif
#ifdef PS5_ARM_NATIVE_HEADER
        if (use_hosts && checked_gpu_pages && native.arm_direct_memory())
            pages.reserve_arena();
#endif
        time_fallback = native.detailed_timing();
        single_fallback = native.primary_execution() || native.enable_coverage(0);
        enable_batches(rosetta::Backend::arm64);
        enable_native_blocks();
        std::fprintf(stderr, "CPU_BACKEND %s\n", mode == Mode::native ? "native-arm64" :
                     mode == Mode::reference_aot ? "fexcore-aot" : "fexcore");
    }
#ifdef PS5_ARM_OWNER
    unsigned create(Registers regs) override {
        const auto id = CheckedEngine::create(regs);
        // Contexts for callbacks bypass this override. Even a late callback
        // after worker creation must stay on the session owner.
        if (use_hosts) {
            if (first_child == UINT_MAX) first_child = id + 1;
            else hosts.try_emplace(id);
        }
        return id;
    }
#ifdef PS5_ARM_NATIVE_HEADER
    std::vector<uint64_t> checkpoint_owner(ps5::checkpoint::Archive& ar) {
        reject_fence_reentry();
        if (!admitted || !use_hosts || !native.primary_execution() || !checked_gpu_pages ||
            first_child != 1 || (ar.loading() && !hosts.empty()))
            throw std::runtime_error("checkpoint_native_owner");
#if defined(PS5_ARM_WORKER_SHADOW) || defined(PS5_FEX_REPLAY) || defined(PS5_ARM_SERVICE_PROBE)
        throw std::runtime_error("checkpoint_native_instrumentation");
#endif
        // Scoped workers occupy consecutive CPU slots. A callback-only slot
        // must never acquire a worker role by replaying a virtual create().
        transfer_state(ar, true);
        auto slots = checkpoint_slots();
        if (hosts.size() + 1 != slots.size()) throw std::runtime_error("checkpoint_native_roles");
        for (unsigned i = 1; i < slots.size(); ++i)
            if (!hosts.contains(i)) throw std::runtime_error("checkpoint_native_roles");
        return slots;
    }
#endif
    arm_native::Stats thread_stats() const { return stats; }
    std::thread::id host_id(unsigned thread) const {
        auto it = hosts.find(thread);
        return it != hosts.end() && it->second ? it->second->id() : std::thread::id{};
    }
#ifdef PS5_ARM_WORKER_SHADOW
    arm_native::WorkerShadowStats worker_shadow_stats() const { return shadow_stats; }
#endif
#ifdef PS5_ARM_NATIVE_READ_STATS
    uint64_t text_read_hits() const { return text_reads; }
    uint64_t span_hits() const { return host_span_hits(); }
    uint64_t span_writes() const { return host_span_writes(); }
#endif
    bool read_scalar_text(uint64_t pc, std::span<uint8_t> out) override {
        // Match Engine::read's immutable instruction inspection, including
        // execute-only text. No guest data grant or cross-page borrow.
        if (!use_hosts || (out.size() != 5 && out.size() != 6) ||
            out.size() > 4096 - pc % 4096 || !service_read_ready(pc, out.size())) return false;
        const auto* code = pages.text(pc);
        if (!code) return false;
        std::memcpy(out.data(), code, out.size());
        return true;
    }
    Exit run_with_scalar(unsigned thread, uint64_t budget, Clock::time_point limit, uint64_t stop,
                         NativeScalarService& calls) override {
#ifdef PS5_NATIVE_COMPILED_SERVICES
        bool eligible = !calls.scoped && limit == Clock::time_point::max() &&
                        (!worker_gpu_pending() || pages.has_gpu_fences());
#ifdef PS5_NATIVE_SCOPED_RET
        if (calls.scoped)
            eligible = limit != Clock::time_point::max() && !stop && budget > 2 &&
                       !worker_gpu_pending() && !fence_host && !calls.scoped->interrupted.load();
#endif
        if (eligible && admitted && thread < first_child && (lazy || native.cold_active()) &&
            calls.admit && calls.max_calls &&
            !calls.completed && !calls.pending_ret) {
            reject_fence_reentry();
            paused_at_service = false;
            // Bounded native dispatch reserves the final deadline poll.
            arm_native::ScalarRun scalar{calls, budget - bool(calls.scoped),
                                         static_cast<CheckedEngine*>(this), invoke_scalar};
            return run_owned(thread, budget, limit, stop, &scalar);
        }
#endif
        return run(thread, budget, limit, stop);
    }
    bool arm_active() const { return use_hosts; }
    bool service_timing() const { return use_hosts && native.detailed_timing(); }
    NativeServiceText* service_text() { return use_hosts ? this : nullptr; }
#ifdef PS5_ARM_SERVICE_PROBE
    Snapshot service_snapshot(unsigned thread) const override {
        if (!use_hosts || !paused_at_service || !resident_owner(thread)) return {};
        return {true, native.resident_arm_service(), worker_gpu_pending()};
    }

    void begin_observation(unsigned thread, const Exit& trap) const override {
        auto& o = observation;
        o.phase = Observation::idle;
        o.pre = {};
        if (!use_hosts || !paused_at_service || thread >= first_child || !resident_owner(thread) ||
            !o.same_trap(trap)) return;
        o.pre.resident = true;
        o.pre.gpu_pending = worker_gpu_pending();
        o.pre.charged = native.service_bank(o.paused.rip, pages.text_epoch(), o.bank);
        o.thread = thread;
        o.mutations = service_mutations;
        o.reads = 0;
        o.phase = Observation::reading;
    }

    Continuation observe_service(unsigned thread, const Exit& trap, uint64_t slot, uint64_t ret) const override {
        auto& o = observation;
        if (o.phase != Observation::reading) return {};
        o.phase = Observation::idle;
        auto pre = o.pre;
        if (!pre.charged || !paused_at_service || thread != o.thread || !resident_owner(thread) || !o.same_trap(trap) ||
            o.mutations != service_mutations || o.reads != 3) return pre;
        const auto& [stack, target, stub] = o.operands;
        if (stack.address != o.paused.rsp || stack.size != 8 || stack.value != ret ||
            target.address != slot || target.size != 8 || target.value != trap.trap_pc ||
            stub.address != trap.trap_pc || stub.size != 2 || stub.value != 0xc3cc) return pre;
        pre.operands = true;
        if (!ret || !slot || (stack.address & 15) != 8 || !o.bank.matches_gprs(o.paused) ||
            (pre.gpu_pending && (!checked_gpu_pages || !pages.has_gpu_fences())) ||
            !service_controls(o.flags, o.mxcsr)) return pre;
        static std::atomic<uint64_t> next{1};
        pre.token = next.fetch_add(1, std::memory_order_relaxed);
        pre.xmm0 = o.bank.lo[0][0];
        pre.xmm1 = o.bank.lo[1][0];
        pre.eligible = true;
        o.pre = pre;
        o.ret = ret;
        o.phase = Observation::ready;
        return pre;
    }

    bool verify_service(unsigned thread, const Continuation& pre, const Exit& stopped,
                        uint64_t result, unsigned bytes) const override {
        auto& o = observation;
        const bool committed = o.phase == Observation::committed;
        o.phase = Observation::idle;
        if (!committed || thread != o.thread || !resident_owner(thread) || pre != o.pre ||
            o.mutations != service_mutations || !o.same_return(stopped) || (bytes != 4 && bytes != 8))
            return false;
        uint32_t flags, mxcsr;
        FexExecutor::ServiceBank current;
        if (!service_controls(flags, mxcsr) || flags != o.flags || mxcsr != o.mxcsr ||
            !native.service_bank(o.paused.rip, pages.text_epoch(), current)) return false;
        o.bank.gpr[4] += 8;
        o.bank.dirty |= 1;
        std::memcpy(&o.bank.lo[0][0], &result, bytes);
        return current.matches_gprs(stopped.state) && current == o.bank;
    }
#endif
    uint64_t service_text_epoch() const override {
        return use_hosts && service_text_ready() ? pages.text_epoch() : 0;
    }
    bool read_service_text(uint64_t pc, std::span<uint8_t> bytes) override {
        return use_hosts && checked_service_text(pc, bytes);
    }
    bool read_service_operand(uint64_t address, std::span<uint8_t> bytes) override {
        // Only the paused owner calls this, after the synchronous quantum has
        // returned. A miss leaves the output untouched, including on fences
        // when page fencing is disabled. No borrowed pointer escapes.
        const auto size = bytes.size();
        if (!use_hosts || !paused_at_service || (size != 8 && size != 2) ||
            size > 4096 - address % 4096 || !service_read_ready(address, size)) return false;
        // The full-page shared mapping must grant data reads, even for code.
        // Hooked tails and nonshared storage cannot resolve through this TLB.
        const auto* source = pages.lookup(address, size, 4);
        if (!source) return false;
        std::memcpy(bytes.data(), source, size);
#ifdef PS5_ARM_SERVICE_PROBE
        observation.record(address, bytes);
#endif
        return true;
    }
    void release_host(unsigned thread) {
        reject_fence_reentry();
        auto it = hosts.find(thread);
        if (it == hosts.end() || !it->second) return;
        // No quantum is in flight. Keep the role for a later explicit enqueue.
#ifdef PS5_ARM_WORKER_SHADOW
        discard_shadow(thread);
#endif
        it->second.reset();
        --stats.active_workers;
    }
    ~FexEngine() override {
#ifdef PS5_ARM_WORKER_SHADOW
        if (shadow_enabled) std::fprintf(stderr,
            "ARM_WORKER_COHERENCE checks=%llu vectors=%llu rsp_mismatches=%llu vector_mismatches=%llu\n",
            shadow_stats.pending_checks, shadow_stats.clean_vectors, shadow_stats.rsp_mismatches,
            shadow_stats.vector_mismatches);
        if (shadow_enabled) std::fprintf(stderr,
            "ARM_WORKER_SHADOW snapshots=%llu resumes=%llu restores=%llu pending=%llu unavailable=%llu mismatches=%llu\n",
            shadow_stats.snapshots, shadow_stats.resumes, shadow_stats.restores, shadow_stats.pending,
            shadow_stats.unavailable, shadow_stats.mismatches);
#endif
        if (use_hosts) std::fprintf(stderr, "ARM_NATIVE_THREADS workers=%u handoffs=%llu gpu_owner_runs=%llu\n",
                                    stats.workers, stats.handoffs, stats.gpu_owner_runs);
    }
#ifdef PS5_NATIVE_CHECKED_RET
    std::optional<Exit> try_checked_service_ret(unsigned thread, uint64_t budget, Clock::time_point limit,
                                                uint64_t stop, const Exit& trap) override {
        if (fence_host || (require_admission && !admitted)) return std::nullopt;
#ifdef PS5_ARM_SERVICE_RESUME
        const auto candidate = offered_controls;
        clear_controls();
        const bool matching = candidate.pc && paused_at_service && candidate.pc == trap.state.rip &&
                              use_hosts && thread < first_child && resident_owner(thread);
#endif
#ifdef PS5_ARM_SERVICE_PROBE
        auto& o = observation;
        const bool observed = o.phase == Observation::ready && paused_at_service && thread == o.thread &&
                              stop == o.ret && o.same_trap(trap) && resident_owner(thread);
        o.phase = Observation::idle;
#endif
        paused_at_service = false;
        if (thread >= first_child && hosts.contains(thread)) return std::nullopt;
        auto result = CheckedEngine::try_checked_service_ret(thread, budget, limit, stop, trap);
#ifdef PS5_ARM_SERVICE_RESUME
        // The checked C3 validator has reread the live slot and committed
        // RIP and RSP. C3 preserves EFLAGS and MXCSR. A decline must never
        // offer the old controls to the ordinary fallback.
        if (matching && result)
            checked_controls = {result->state.rip, candidate.flags, candidate.mxcsr, result->state.fs};
#endif
#ifdef PS5_ARM_SERVICE_PROBE
        if (observed && result && budget && unspent() == budget - 1 && o.same_return(*result))
            o.phase = Observation::committed;
#endif
        return result;
    }
#endif
#endif
    Exit run(unsigned thread, uint64_t budget, Clock::time_point limit, uint64_t stop) override {
#ifdef PS5_ARM_OWNER
        if (require_admission && !admitted) throw std::logic_error("arm_program_not_admitted");
        reject_fence_reentry();
        paused_at_service = false;
#ifdef PS5_ARM_SERVICE_PROBE
        observation.phase = Observation::idle;
#endif
        if (thread >= first_child) {
            auto it = hosts.find(thread);
            if (it == hosts.end()) return run_owned(thread, budget, limit, stop);
            const bool pending_gpu = worker_gpu_pending();
#if defined(PS5_NATIVE_SCOPED_RET) && !defined(PS5_ARM_WORKER_SHADOW) && !defined(PS5_ARM_SERVICE_PROBE)
            // A completed budget or offered service continuation can run one
            // quantum here. run_owned still switches guest contexts and checks
            // the live return. A first dispatch always starts the worker.
            if (consume_owner_resume(thread) && !pending_gpu && !stop && budget && it->second)
                return run_owned(thread, budget, limit, stop);
#endif
            if (!pending_gpu || worker_fences) {
                auto& host = it->second;
                if (!host) {
                    host = std::make_unique<arm_native::Worker>();
                    ++stats.workers;
                    ++stats.active_workers;
                }
                ++stats.handoffs;
                Exit result;
                auto job = [&] {
#ifdef PS5_ARM_WORKER_SHADOW
                    if (shadow_enabled) {
                        // One Worker owns exactly one host thread until release.
                        // The owner cannot dispatch while this worker is parked
                        // to borrow a synchronous GPU callback.
                        static thread_local arm_native::WorkerBank bank;
                        struct Reset {
                            arm_native::WorkerBank*& slot;
                            ~Reset() { slot = nullptr; }
                        } reset{worker_bank};
                        worker_bank = &bank;
                        result = run_owned(thread, budget, limit, stop);
                        save_shadow(thread, result.state);
                        return;
                    }
#endif
                    result = run_owned(thread, budget, limit, stop);
                };
                if (pending_gpu) {
                    // Only a real retirement borrows the caller. Clear the route
                    // even when the quantum throws or leaves the fence pending.
                    struct Reset {
                        arm_native::Worker*& slot;
                        ~Reset() { slot = nullptr; }
                    } reset{fence_host};
                    fence_host = host.get();
                    host->invoke(job);
                } else {
                    host->invoke(job);
                }
                return result;
            }
#ifdef PS5_ARM_WORKER_SHADOW
            discard_shadow(thread);
#endif
            ++stats.gpu_owner_runs;
        }
#endif
        return run_owned(thread, budget, limit, stop);
    }
private:
    Exit run_owned(unsigned thread, uint64_t budget, Clock::time_point limit, uint64_t stop,
                   arm_native::ScalarRun* scalar = nullptr) {
#ifdef PS5_FEX_REPLAY
        const auto pc = replay.before(*this, thread, budget, stop);
#endif
        native.begin();
        auto result = run_quantum<true>(thread, budget, limit, stop, scalar);
#ifdef PS5_ARM_OWNER
        if (scalar) budget += scalar->closed;
#endif
        native.end(budget - unspent(), result.reason == Reason::budget);
#ifdef PS5_ARM_OWNER
        paused_at_service = result.reason == Reason::service && result.detail == "int3";
#ifdef PS5_ARM_SERVICE_PROBE
        if (paused_at_service) observation.paused = result.state;
#endif
#endif
#ifdef PS5_FEX_REPLAY
        replay.finish(pc, result.reason, budget);
#endif
        return result;
    }
};
#endif
}

std::optional<GpuLease> pin_gpu(Engine& engine, uint64_t address, uint64_t size, bool write) {
#ifdef PS5_FEXCORE
    if (auto* backend = dynamic_cast<CheckedEngine*>(&engine))
        return backend->pin_output(address, size, write);
#endif
    return {};
}

bool current_gpu(Engine& engine, const GpuLease& lease, bool write) {
#ifdef PS5_FEXCORE
    if (auto* backend = dynamic_cast<CheckedEngine*>(&engine))
        return backend->current_output(lease, write);
#endif
    return false;
}

void commit_gpu(Engine& engine, const GpuLease& lease) {
#ifdef PS5_FEXCORE
    if (auto* backend = dynamic_cast<CheckedEngine*>(&engine)) return backend->commit_output(lease);
#endif
    throw std::invalid_argument("invalid_gpu_lease");
}

std::shared_ptr<const GpuVersion> gpu_version(Engine& engine) {
    if (auto* backend = dynamic_cast<CheckedEngine*>(&engine)) return backend->version();
    return {};
}

void retain_gpu(Engine& engine, std::shared_ptr<const GpuVersion> next) {
    auto* backend = dynamic_cast<CheckedEngine*>(&engine);
    if (!backend) throw std::invalid_argument("unsupported_gpu_version");
    backend->retain_output(std::move(next));
}

void finish_submission(Engine& engine) {
    if (auto* backend = dynamic_cast<CheckedEngine*>(&engine)) {
        if (!backend->version()) backend->join_gpu("submission");
    } else engine.finish_gpu_writes();
}

void watch_uma_outputs(Engine& engine, uint32_t sequence, std::span<const GpuWriteRange> ranges,
                       std::FILE* log) {
    dynamic_cast<CheckedEngine&>(engine).watch_outputs(sequence, ranges, log);
}

void release_guest_host(Engine& engine, unsigned thread) {
#ifdef PS5_ARM_OWNER
    if (auto* fex = dynamic_cast<FexEngine*>(&engine)) fex->release_host(thread);
#else
    (void)engine;
    (void)thread;
#endif
}

bool arm_native_active(const Engine& engine) {
#ifdef PS5_ARM_OWNER
    if (const auto* fex = dynamic_cast<const FexEngine*>(&engine)) return fex->arm_active();
#else
    (void)engine;
#endif
    return false;
}

bool arm_program_present() {
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
    return true;
#else
    return false;
#endif
}

bool arm_runtime_available() {
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE) && defined(PS5_NATIVE_COMPILED_SERVICES)
    // A checked plan and bounded owner preparation both require FEX metrics.
    return generated_arm_available(true) && arm_native::Dispatcher::only_owner_programs();
#else
    return false;
#endif
}

bool arm_owner_available() {
#if !defined(PS5_ARM_OWNER) || defined(PS5_FEX_REPLAY)
    return false;
#elif defined(PS5_ARM_NATIVE_FIXTURE) || defined(PS5_ARM_TRACE_FRAME) || \
    defined(PS5_ARM_WINDOW_REPLAY) || defined(PS5_ARM_MEMORY_STATS) || defined(PS5_ARM_MEMORY_SAMPLE) || \
    defined(PS5_ARM_DISPATCH_STATS) || defined(PS5_ARM_SERVICE_PROBE) || defined(PS5_ARM_WORKER_SHADOW) || \
    defined(PS5_ARM_HOST_SPAN_STATS)
    // Diagnostic programs may lack owner graphs, but still require admission.
    return arm_cold_available() || generated_arm_available(true);
#else
    return arm_cold_available() || arm_runtime_available();
#endif
}

bool arm_session_active(const Engine& engine) {
#ifdef PS5_ARM_OWNER
    if (auto* fex = dynamic_cast<const FexEngine*>(&engine)) return fex->arm_session_active();
#else
    (void)engine;
#endif
    return false;
}

uint64_t native_reference_paths(const Engine& engine) {
#ifdef PS5_FEXCORE
    if (auto* fex = dynamic_cast<const FexEngine*>(&engine)) return fex->reference_paths();
#else
    (void)engine;
#endif
    return 0;
}

bool native_checkpoint_view(const Engine& engine, uint64_t address, uint64_t size,
                            unsigned flags, bool gpu_read, bool gpu_write) {
    const auto* owner = dynamic_cast<const CheckedEngine*>(&engine);
    return owner && owner->checkpoint_view(address, size, flags, gpu_read, gpu_write);
}

std::vector<uint64_t> checkpoint_native(Engine& engine, ps5::checkpoint::Archive& ar) {
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
    if (auto* fex = dynamic_cast<FexEngine*>(&engine)) return fex->checkpoint_owner(ar);
#else
    (void)engine;
    (void)ar;
#endif
    throw std::runtime_error("checkpoint_native_owner");
}

arm_native::CallbackProof native_callback(const Engine& engine, arm_native::CallbackTarget target) {
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
    if (auto* fex = dynamic_cast<const FexEngine*>(&engine)) return fex->callback(target);
#else
    (void)engine;
    (void)target;
#endif
    return {};
}

std::optional<uint32_t> native_bsearch_flags(const Engine& engine, unsigned thread, const Registers& r,
                                              uint64_t stub, size_t stub_size, size_t body_size) {
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
    if (auto* fex = dynamic_cast<const FexEngine*>(&engine))
        return fex->bsearch_flags(thread, r, stub, stub_size, body_size);
#else
    (void)engine; (void)thread; (void)r; (void)stub; (void)stub_size; (void)body_size;
#endif
    return {};
}

void finish_native_bsearch(Engine& engine, unsigned thread, uint64_t last, uint32_t flags) {
#if defined(PS5_ARM_NATIVE_HEADER) && defined(PS5_FEXCORE)
    dynamic_cast<FexEngine&>(engine).finish_bsearch(thread, last, flags);
#else
    (void)engine; (void)thread; (void)last; (void)flags;
    throw std::logic_error("unsupported_native_bsearch");
#endif
}

void offer_comparison_resume(Engine& engine, unsigned thread, const Registers& r) {
#ifdef PS5_NATIVE_SCOPED_RET
    if (auto* fex = dynamic_cast<FexEngine*>(&engine)) fex->offer_comparison_resume(thread, r);
#else
    (void)engine;
    (void)thread;
    (void)r;
#endif
}

void offer_scoped_return(Engine& engine, unsigned thread, const Exit& trap, uint64_t caller) {
#ifdef PS5_NATIVE_SCOPED_RET
    if (auto* fex = dynamic_cast<FexEngine*>(&engine)) fex->offer_scoped_return(thread, trap, caller);
#else
    (void)engine;
    (void)thread;
    (void)trap;
    (void)caller;
#endif
}

bool prepare_arm_session(Engine& engine, Clock::time_point limit) {
#ifdef PS5_ARM_OWNER
    if (auto* fex = dynamic_cast<FexEngine*>(&engine)) return fex->prepare_arm_session(limit);
#else
    (void)engine;
    (void)limit;
#endif
    return false;
}

#ifdef PS5_ARM_OWNER
#ifdef PS5_ARM_NATIVE_FIXTURE
bool resident_thread_for_test(const Engine& engine, unsigned thread) {
    return dynamic_cast<const CheckedEngine&>(engine).resident_thread(thread);
}
#endif
#ifdef PS5_ARM_NATIVE_READ_STATS
uint64_t privileged_text_reads_for_test(const Engine& engine) {
    return dynamic_cast<const FexEngine&>(engine).text_read_hits();
}

uint64_t host_span_hits_for_test(const Engine& engine) {
    return dynamic_cast<const FexEngine&>(engine).span_hits();
}

uint64_t host_span_writes_for_test(const Engine& engine) {
    return dynamic_cast<const FexEngine&>(engine).span_writes();
}
#endif

NativeServiceText* native_service_text(Engine& engine) {
    if (auto* fex = dynamic_cast<FexEngine*>(&engine)) return fex->service_text();
    return nullptr;
}
#endif

bool arm_native_service_timing(const Engine& engine) {
#ifdef PS5_ARM_OWNER
    if (const auto* fex = dynamic_cast<const FexEngine*>(&engine)) return fex->service_timing();
#else
    (void)engine;
#endif
    return false;
}

unsigned create_constructor(Engine& engine, Registers regs) {
#ifdef PS5_ARM_OWNER
    if (auto* fex = dynamic_cast<FexEngine*>(&engine)) return fex->CheckedEngine::create(regs);
#endif
    return engine.create(regs);
}

#ifdef PS5_ARM_OWNER
#ifdef PS5_ARM_WORKER_SHADOW
arm_native::WorkerShadowStats arm_native::worker_shadow_stats(Engine& engine) {
    return dynamic_cast<FexEngine&>(engine).worker_shadow_stats();
}
#endif
arm_native::Stats arm_native::thread_stats(Engine& engine) {
    return dynamic_cast<FexEngine&>(engine).thread_stats();
}
std::thread::id arm_native::host_id(const Engine& engine, unsigned thread) {
    return dynamic_cast<const FexEngine&>(engine).host_id(thread);
}
#endif

std::unique_ptr<Engine> preparation_engine() { return std::make_unique<PreparationEngine>(); }

std::unique_ptr<Engine> native_arm64() {
#ifdef PS5_ARM_OWNER
    if (arm_owner_available()) return std::make_unique<FexEngine>(FexEngine::Mode::native);
#endif
    throw std::runtime_error("arm_runtime_unavailable");
}

#ifdef PS5_FEXCORE
std::unique_ptr<Engine> fexcore(bool aot) {
    return std::make_unique<FexEngine>(aot ? FexEngine::Mode::reference_aot : FexEngine::Mode::reference);
}
#else
bool fexcore_primary_available() { return false; }
bool arm_cold_available() { return false; }
bool generated_arm_available(bool) { return false; }
std::unique_ptr<Engine> fexcore(bool) { throw std::runtime_error("fexcore_unavailable"); }
#endif

void enable_rosetta(Engine& engine) {
    dynamic_cast<CheckedEngine&>(engine).enable_batches(rosetta::Backend::rosetta);
}

NativeBlockStats native_block_stats(const Engine& engine) {
    return dynamic_cast<const CheckedEngine&>(engine).block_stats();
}

// Test diagnostic only. No per-instruction runtime counter in the hot path.
unsigned translated_memory_guards_for_test(const Engine& engine) {
    return dynamic_cast<const CheckedEngine&>(engine).memory_guard_count();
}

unsigned translated_span_edges_for_test(const Engine& engine) {
    return dynamic_cast<const CheckedEngine&>(engine).translated_span_edges();
}

bool try_detach_prt(Engine& engine, uint64_t address, uint64_t size, std::span<const PrtRange> ranges) {
#ifdef PS5_FEXCORE
    if (auto* backend = dynamic_cast<FexEngine*>(&engine)) return backend->detach_prt(address, size, ranges);
#endif
    return false;
}

void enable_native_blocks(Engine& engine) {
    dynamic_cast<CheckedEngine&>(engine).enable_native_blocks();
}

void enable_arm64_batches(Engine& engine) {
    dynamic_cast<CheckedEngine&>(engine).enable_batches(rosetta::Backend::arm64);
}

void enable_loop_batching(Engine& engine) {
    if (auto* backend = dynamic_cast<CheckedEngine*>(&engine)) backend->enable_loop_batching();
}

void enable_native_instruction_guard(Engine& engine) {
    if (auto* backend = dynamic_cast<CheckedEngine*>(&engine)) backend->enable_native_instruction_guard();
}

void set_scoped_tsc(Engine& engine, void* context, uint64_t (*read)(void*)) {
    dynamic_cast<CheckedEngine&>(engine).set_scoped_tsc(context, read);
}

void enable_scoped_vdivss(Engine& engine) {
    dynamic_cast<CheckedEngine&>(engine).enable_scoped_vdivss();
#ifdef PS5_FEXCORE
    if (auto* fex = dynamic_cast<FexEngine*>(&engine)) fex->enable_scoped_ss();
#endif
}

#ifdef PS5_FEXCORE
std::unique_ptr<Engine> shared_unicorn(FexMemory& memory) { return std::make_unique<Unicorn>(memory); }
#endif
std::unique_ptr<Engine> unicorn() { return std::make_unique<Unicorn>(); }
}
