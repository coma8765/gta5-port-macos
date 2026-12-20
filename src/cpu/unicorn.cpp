#include "ps5/cpu.hpp"
#include "vex.hpp"
#include "aes_rounds.hpp"
#include "forward_copy.hpp"
#include "complement_copy.hpp"
#include "paeth.hpp"
#include "vector.hpp"
#include <unicorn/unicorn.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <iterator>
#include <map>
#include <sys/sysctl.h>
#include <stdexcept>
#include <vector>

namespace ps5::cpu {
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

class CheckedMemory final : public GuestMemory {
    Engine& engine;
    struct Mapping { uint64_t start; unsigned flags; bool gpu{}; };
    // Keyed by exclusive end. Unicorn rejects overlapping mappings.
    std::map<uint64_t, Mapping> mappings;
    uint64_t immutable_end{};
    // Engine-local, direct-mapped instruction bytes. Keep tags contiguous
    // so invalidating every slot never touches the 64 KiB of text.
    static constexpr size_t page_size = 4096, slots = 16;
    std::array<uint64_t, slots> text_bases;
    std::array<std::array<uint8_t, page_size>, slots> text_pages;

    CopyResult validate(uint64_t address, size_t size, unsigned permission) const {
        if (size > UINT64_MAX - address) return CopyResult::overflow;
        const auto end = address + size;
        for (auto it = mappings.upper_bound(address); address < end; ++it) {
            if (it == mappings.end() || it->second.start > address) return CopyResult::unmapped;
            if (!(it->second.flags & permission)) return CopyResult::protected_access;
            address = it->first;
        }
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

    void record(uint64_t address, uint64_t size, unsigned flags) {
        if ((flags & 3) == 1) immutable_end = std::max(immutable_end, address + size);
        invalidate_text();
        mappings.emplace(address + size, Mapping{address, flags});
    }

    bool gpu_readable(uint64_t address, uint64_t size, bool writable = false) const {
        if (!size || size > UINT64_MAX - address) return false;
        const auto end = address + size;
        for (auto it = mappings.upper_bound(address); address < end; ++it) {
            if (it == mappings.end() || it->second.start > address || !it->second.gpu ||
                (writable && it->second.flags != 6)) return false;
            address = it->first;
        }
        return true;
    }

    void protect_data(uc_engine* uc, uint64_t address, uint64_t size, unsigned flags) {
        invalidate_text();
        constexpr uint64_t page = 16 * 1024;
        auto data = [](unsigned f) { return f == 4 || f == 6; };
        if (!data(flags) || !size || size > UINT64_MAX - address || (address | size) % page)
            throw std::invalid_argument("invalid_data_protection");
        const auto end = address + size;
        const auto first = mappings.upper_bound(address);
        auto last = first;
        for (auto cursor = address; cursor < end; ++last) {
            // A partial tail cannot participate even if Unicorn backs it
            // with an entire physical page. Exclude guard and code pages.
            if (last == mappings.end() || last->second.start > cursor ||
                last->first % 4096 || !data(last->second.flags))
                throw std::invalid_argument("invalid_data_range");
            cursor = last->first;
        }

        // Allocate all replacement nodes before changing backend permissions.
        // Preserve the original CPU and GPU state of the two outer fragments.
        decltype(mappings) replacement;
        if (first->second.start < address) replacement.emplace(address, first->second);
        replacement.emplace(end, Mapping{address, flags, true});
        const auto tail = std::prev(last);
        if (tail->first > end)
            replacement.emplace(tail->first, Mapping{end, tail->second.flags, tail->second.gpu});

        auto protect = [&](auto it, unsigned f) {
            const auto begin = std::max(address, it->second.start);
            const auto length = std::min(end, it->first) - begin;
            return uc_mem_protect(uc, begin, length, f == 4 ? UC_PROT_READ : UC_PROT_READ | UC_PROT_WRITE);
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

    // Fetch instruction bytes from executable mappings, including execute-only
    // guest text. Data operands still go through read() and write().
    CopyResult fetch(uint64_t address, std::span<uint8_t> bytes) {
        // The tag certifies execute permission for the entire page. Keep
        // cross-page instructions on the checked path for both mappings.
        const auto offset = address % page_size;
        const auto slot = (address / page_size) % slots;
        if (bytes.size() <= page_size - offset && text_bases[slot] == address - offset) {
            std::copy_n(text_pages[slot].data() + offset, bytes.size(), bytes.data());
            return CopyResult::ok;
        }
        auto result = validate(address, bytes.size(), 1);
        if (result == CopyResult::ok) engine.read(address, bytes);
        return result;
    }

    CopyResult read(uint64_t address, std::span<uint8_t> bytes) override {
        auto result = validate(address, bytes.size(), 4);
        if (result == CopyResult::ok) engine.read(address, bytes);
        return result;
    }

    CopyResult write(uint64_t address, std::span<const uint8_t> bytes) override {
        auto result = validate(address, bytes.size(), 2);
        if (result == CopyResult::ok) engine.write(address, bytes);
        return result;
    }
};

// One owner runs and mutates the engine. Only cancel() may be called concurrently.
class Unicorn final : public Engine {
    std::unique_ptr<uc_engine, decltype(&uc_close)> engine{nullptr, uc_close};
    CheckedMemory checked{*this};
    Context initial{nullptr, uc_context_free};
    struct Thread {
        Context saved;
        uint64_t service_stop{};
        bool at_service{};
    };
    std::vector<Thread> threads;
    std::unique_ptr<rosetta::Worker> worker;
    bool batch_complement_copy{};
    std::atomic<bool> cancelled{};
    bool started{};
    Clock::time_point deadline;
    uint64_t remaining{}, instruction_pc{};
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

    void halt(Reason why, const char* message = "") {
        reason = why;
        detail = message;
        uc_emu_stop(engine.get());
    }

    bool deadline_expired() const {
#ifdef PS5_TEST_DEADLINE_POLLS
        ++deadline_polls;
#endif
        return Clock::now() >= deadline;
    }

    // A new stop can lie inside a block cached on an earlier dispatch.
    // Unicorn's translation-time end address alone misses those stops.
    uint64_t checkpoint{}, service_stop{};
    bool at_stop(uint64_t pc) const {
        return pc && (pc == checkpoint || pc == service_stop);
    }
    static void instruction(uc_engine* uc, uint64_t pc, uint32_t size, void* arg) {
        auto& self = *static_cast<Unicorn*>(arg);
        self.instruction_pc = pc;
        self.saved_start.reset();
        if (self.at_stop(pc)) self.halt(Reason::stopped);
        else if (!self.remaining) self.halt(Reason::budget);
        else if (self.cancelled.load(std::memory_order_relaxed))
            self.halt(Reason::cancelled, "cancelled");
        else if ((--self.remaining & 1023) == 0 && self.deadline_expired())
            self.halt(Reason::cancelled, "deadline");
        else {
            self.started = true;
            if (size < 3 || size > 9 || size == 7) return;
            if (const auto* op = self.checked.immutable_text(uc, pc)) {
                if (self.batch_complement_copy && !self.service_stop && size == 5 &&
                    pc % 4096 <= 4096 - complement_copy::update_width &&
                    complement_copy::bytes(op, {0x48,0x63,0x44,0x24})) {
#ifdef PS5_TEST_DEADLINE_POLLS
                    const auto before = self.remaining;
#endif
                    auto cancelled = [&] { return self.cancelled.load(std::memory_order_relaxed); };
                    auto poll = [&] { return !self.deadline_expired(); };
                    if (!complement_copy::batch<false>(uc, self.checked, op, pc, self.checkpoint, self.remaining, self.worker.get(), poll, cancelled) ||
                        !complement_copy::batch<true>(uc, self.checked, op, pc, self.checkpoint, self.remaining, self.worker.get(), poll, cancelled))
                        self.halt(Reason::fault, self.worker ? "rosetta_batch_failed" : "complement_copy_commit_failed");
#ifdef PS5_TEST_DEADLINE_POLLS
                    if (self.remaining < before) ++complement_batches;
#endif
                    return;
                }
#ifdef __ARM_FEATURE_AES
                if (!self.service_stop && size == 4 && op[0] == 0x83 && pc % 4096 <= 4096 - aes_rounds::width &&
                    op[1] == 0x7d && op[3] == 10) {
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
#endif
                if (!self.service_stop && size == 3 && op[0] == 0x8b && pc % 4096 <= 4096 - 123 &&
                    op[1] == 0x45 && op[3] == 0x3b && op[4] == 0x45) {
                    if (!paeth::batch(uc, self.checked, op, pc, self.checkpoint, self.remaining))
                        self.halt(Reason::fault, "paeth_commit_failed");
                    return;
                }
                if (!self.service_stop && size == 3 && op[0] == 0x8a && pc % 4096 <= 4096 - forward_copy::fill_width &&
                    op[1] == 0x4d && self.checkpoint - pc >= forward_copy::fill_width) {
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
                if (!self.service_stop && size == 4 && op[0] == 0x48 && pc % 4096 <= 4096 - forward_copy::width &&
                    op[1] == 0x8b && op[2] == 0x45 && self.checkpoint - pc >= forward_copy::width) {
                    if (!forward_copy::batch(uc, self.checked, op, self.remaining))
                        self.halt(Reason::fault, "copy_commit_failed");
                    return;
                }
                if ((op[0] & 0xfe) != 0xc4) return;
            }
            const auto step = correct_vex(uc, self.checked, pc, size);
            if (step.next) {
                if (uc_reg_write(uc, UC_X86_REG_RIP, &step.next) != UC_ERR_OK)
                    self.halt(Reason::fault, "invalid_instruction");
            } else if (step.detail) {
                self.fault_address = step.fault;
                self.halt(Reason::fault, step.detail);
            }
        }
    }

    static void interrupt(uc_engine* uc, uint32_t vector, void* arg) {
        auto& self = *static_cast<Unicorn*>(arg);
        // INT $3 also raises vector 3. Only the single-byte INT3 is a service trap.
        uint8_t opcode{};
        if (vector == 3 && uc_mem_read(uc, self.instruction_pc, &opcode, 1) == UC_ERR_OK &&
            opcode == 0xcc)
            self.halt(Reason::service, "int3");
        else self.halt(Reason::fault, "unsupported_interrupt");
    }

    static void syscall(uc_engine*, void* arg) {
        static_cast<Unicorn*>(arg)->halt(Reason::fault, "unsupported_syscall");
    }

    static bool invalid_access(uc_engine*, uc_mem_type, uint64_t address, int, int64_t, void* arg) {
        static_cast<Unicorn*>(arg)->fault_address = address;
        return false; // Never map or retry an access from the fault handler.
    }

    Registers state() const {
        auto read = [&](int id) {
            uint64_t value{};
            check(uc_reg_read(engine.get(), id, &value));
            return value;
        };
        return {read(UC_X86_REG_RIP), read(UC_X86_REG_RSP), read(UC_X86_REG_FS_BASE),
                read(UC_X86_REG_RAX), read(UC_X86_REG_RDI), read(UC_X86_REG_R11), read(UC_X86_REG_RSI),
                read(UC_X86_REG_RDX), read(UC_X86_REG_RCX), read(UC_X86_REG_R8), read(UC_X86_REG_R9),
                read(UC_X86_REG_RBP)};
    }

public:
    Unicorn() {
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
        initial = snapshot();
    }

    GuestMemory& memory() override { return checked; }

    // Check the original access before MMIO-style alignment or splitting.
    // Unicorn still reports some vector stores as separate writes. Preserve
    // up to one 64-byte operand across fragments of the same instruction.
    uint64_t tail_end{};
    std::array<uint8_t, 64> saved{};
    std::optional<uint64_t> saved_start;
    bool rejected_tail_write{};

    static void tail_access(uc_engine* uc, uc_mem_type type, uint64_t address, int width,
                            int64_t, void* arg) {
        auto& self = *static_cast<Unicorn*>(arg);
        // uc_emu_stop can finish the current store, including the valid
        // prefix of a rejected operand. Snapshot that prefix first.
        if (type == UC_MEM_WRITE && address < self.tail_end && !self.saved_start) {
            const auto count = self.tail_end - address;
            if (count > self.saved.size() ||
                uc_mem_read(uc, address, self.saved.data(), count) != UC_ERR_OK) {
                self.halt(Reason::fault, "tail_snapshot_failed");
                return;
            }
            self.saved_start = address;
        }
        if (address < self.tail_end && uint64_t(width) <= self.tail_end - address) return;
        if (type == UC_MEM_WRITE) self.rejected_tail_write = true;
        if (!self.fault_address) self.fault_address = std::max(address, self.tail_end);
        self.halt(Reason::fault, type == UC_MEM_WRITE ? "write_protected" : "read_protected");
    }

    void map_tail(uint64_t address, uint64_t size) override {
        if (tail_end || address % 4096 || address > UINT64_MAX - 4096 || !size || size >= 4096)
            throw std::invalid_argument("invalid_tail");
        tail_end = address + size;
        check(uc_mem_map(engine.get(), address, 4096, UC_PROT_READ | UC_PROT_WRITE));
        uc_hook hook;
        check(uc_hook_add(engine.get(), &hook, UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE,
                          reinterpret_cast<void*>(tail_access), this,
                          tail_end > saved.size() ? tail_end - saved.size() : 0, address + 4095));
        checked.record(address, size, 6);
    }

    void map(uint64_t address, uint64_t size, unsigned flags) override {
        if (!size || ((address | size) & 4095) || size > UINT64_MAX - address || flags > 7)
            throw std::invalid_argument("invalid_mapping");
        unsigned prot = ((flags & 4) >> 2) | (flags & 2) | ((flags & 1) << 2);
        check(uc_mem_map(engine.get(), address, size, prot));
        checked.record(address, size, flags);
    }

    void protect_data(uint64_t address, uint64_t size, unsigned flags) override {
        checked.protect_data(engine.get(), address, size, flags);
    }

    bool gpu_readable(uint64_t address, uint64_t size) const override {
        return checked.gpu_readable(address, size);
    }

    bool gpu_writable(uint64_t address, uint64_t size) const override {
        return checked.gpu_readable(address, size, true);
    }

    void write(uint64_t address, std::span<const uint8_t> bytes) override {
        if (bytes.empty()) return;
        // Host writes can replace guest read-only instructions. Unicorn may
        // retain their old translation even when the byte cache is invalid.
        if (!threads.empty() && checked.overlaps_immutable_code(address, bytes.size()))
            check(uc_ctl_flush_tb(engine.get()));
        checked.invalidate_write(address, bytes.size());
        check(uc_mem_write(engine.get(), address, bytes.data(), bytes.size()));
    }

    void read(uint64_t address, std::span<uint8_t> bytes) override {
        if (!bytes.empty()) check(uc_mem_read(engine.get(), address, bytes.data(), bytes.size()));
    }

    unsigned create(Registers regs) override {
        // Always start with pristine general, SIMD, flag and segment registers.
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
        check(uc_context_reg_read(context, UC_X86_REG_RIP, &pc));
        check(uc_context_reg_read(context, UC_X86_REG_RSP, &sp));
        if (!t.at_service || t.service_stop != entry || pc != entry || sp != rsp)
            throw std::runtime_error("invalid_service_context");
        const auto* op = checked.immutable_text(engine.get(), ret_instruction);
        if (!op || *op != 0xc3 || ret_instruction == entry)
            throw std::runtime_error("invalid_service_ret");
        check(uc_context_reg_write(context, UC_X86_REG_RAX, &value));
        check(uc_context_reg_write(context, UC_X86_REG_RIP, &ret_instruction));
        t.at_service = false;
    }

    void set_rax(unsigned thread, uint64_t value) override {
        check(uc_context_reg_write(threads.at(thread).saved.get(), UC_X86_REG_RAX, &value));
    }

    std::array<float, 2> scalar_args(unsigned thread) override {
        auto* context = threads.at(thread).saved.get();
        std::array<float, 4> x{}, y{};
        check(uc_context_reg_read(context, UC_X86_REG_XMM0, x.data()));
        check(uc_context_reg_read(context, UC_X86_REG_XMM1, y.data()));
        return {x[0], y[0]};
    }

    void set_scalar_result(unsigned thread, float value) override {
        auto* context = threads.at(thread).saved.get();
        std::array<float, 4> lanes{};
        check(uc_context_reg_read(context, UC_X86_REG_XMM0, lanes.data()));
        lanes[0] = value;
        check(uc_context_reg_write(context, UC_X86_REG_XMM0, lanes.data()));
    }

    double double_arg(unsigned thread, unsigned index) override {
        if (index > 1) throw std::invalid_argument("invalid_double_arg");
        std::array<uint64_t, 2> xmm{};
        check(uc_context_reg_read(threads.at(thread).saved.get(), index ? UC_X86_REG_XMM1 : UC_X86_REG_XMM0, xmm.data()));
        return std::bit_cast<double>(xmm[0]);
    }

    void set_double_result(unsigned thread, double value) override {
        auto* context = threads.at(thread).saved.get();
        std::array<uint64_t, 2> xmm{};
        check(uc_context_reg_read(context, UC_X86_REG_XMM0, xmm.data()));
        xmm[0] = std::bit_cast<uint64_t>(value);
        check(uc_context_reg_write(context, UC_X86_REG_XMM0, xmm.data()));
    }

    void set_r11(unsigned thread, uint64_t value) override {
        check(uc_context_reg_write(threads.at(thread).saved.get(), UC_X86_REG_R11, &value));
    }

    Exit run(unsigned thread, uint64_t budget, Clock::time_point limit, uint64_t stop) override {
        auto& t = threads.at(thread);
        auto* context = t.saved.get();
        check(uc_context_restore(engine.get(), context));
        auto regs = state();
        if (cancelled.load()) return {Reason::cancelled, regs, "cancelled"};
        if (Clock::now() >= limit) return {Reason::cancelled, regs, "deadline"};
        if (!budget) return {Reason::budget, regs, {}};
        deadline = limit;
        remaining = budget;
        checkpoint = stop;
        service_stop = t.service_stop;
        t.at_service = false;
        reason = Reason::stopped;
        fault_address.reset();
        saved_start.reset();
        rejected_tail_write = false;
        detail = "";
        uc_err result;
        auto resume = regs.rip;
        for (;;) {
            instruction_pc = UINT64_MAX;
            result = uc_emu_start(engine.get(), resume, UINT64_MAX, 0, 0);
            if (result != UC_ERR_INSN_INVALID || reason != Reason::stopped) break;
            uint64_t pc{};
            check(uc_reg_read(engine.get(), UC_X86_REG_RIP, &pc));
            // Some invalid translations never reach UC_HOOK_CODE. Charge
            // exactly one instruction and honor the same stop precedence.
            if (at_stop(pc)) { result = UC_ERR_OK; break; }
            if (instruction_pc != pc) {
                if (!remaining) { reason = Reason::budget; result = UC_ERR_OK; break; }
                --remaining;
                instruction_pc = pc;
                started = true;
            }
            if (cancelled.load() || Clock::now() >= deadline) {
                reason = Reason::cancelled;
                detail = cancelled.load() ? "cancelled" : "deadline";
                result = UC_ERR_OK;
                break;
            }
            auto step = vector_step(engine.get(), checked, pc);
            if (!step.next && !step.detail) step = bmi_step(engine.get(), checked, pc);
            if (!step.next) {
                if (step.detail && std::string_view(step.detail) != "invalid_instruction") {
                    fault_address = step.fault;
                    reason = Reason::fault;
                    detail = step.detail;
                    result = UC_ERR_OK;
                }
                break;
            }
            resume = step.next;
            check(uc_reg_write(engine.get(), UC_X86_REG_RIP, &resume));
        }
        // A fetch fault can precede the next instruction hook. In that case
        // the saved bytes belong to a store that already completed.
        if (saved_start && (rejected_tail_write || result == UC_ERR_WRITE_UNMAPPED ||
                            result == UC_ERR_WRITE_PROT))
            write(*saved_start, std::span(saved).first(tail_end - *saved_start));
        check(uc_context_save(engine.get(), context));
        regs = state();
#ifdef PS5_TEST_DEADLINE_POLLS
        check(uc_reg_read(engine.get(), UC_X86_REG_EFLAGS, &observed_flags));
#endif
        switch (result) {
        case UC_ERR_OK: break;
        case UC_ERR_READ_UNMAPPED: return {Reason::fault, regs, "read_unmapped", 0, fault_address};
        case UC_ERR_WRITE_UNMAPPED: return {Reason::fault, regs, "write_unmapped", 0, fault_address};
        case UC_ERR_FETCH_UNMAPPED: return {Reason::fault, regs, "execute_unmapped", 0, fault_address};
        case UC_ERR_READ_PROT: return {Reason::fault, regs, "read_protected", 0, fault_address};
        case UC_ERR_WRITE_PROT: return {Reason::fault, regs, "write_protected", 0, fault_address};
        case UC_ERR_FETCH_PROT: return {Reason::fault, regs, "execute_protected", 0, fault_address};
        case UC_ERR_INSN_INVALID: return {Reason::fault, regs, "invalid_instruction"};
        default: return {Reason::fault, regs, uc_strerror(result)};
        }
        if (reason == Reason::stopped && !at_stop(regs.rip))
            return {Reason::fault, regs, "unexpected_halt"};
        t.at_service = reason == Reason::stopped && regs.rip == service_stop;
        return {reason, regs, detail,
                reason == Reason::service || reason == Reason::fault ? instruction_pc : 0, fault_address};
    }

    void enable_rosetta() {
        if (!worker) worker = std::make_unique<rosetta::Worker>();
        enable_loop_batching();
    }

    void enable_loop_batching() { batch_complement_copy = true; }

    bool began_execution() const override { return started; }
    void cancel() override { cancelled.store(true); }
};
}

void enable_rosetta(Engine& engine) {
    dynamic_cast<Unicorn&>(engine).enable_rosetta();
}

void enable_loop_batching(Engine& engine) {
    if (auto* backend = dynamic_cast<Unicorn*>(&engine)) backend->enable_loop_batching();
}

std::unique_ptr<Engine> unicorn() { return std::make_unique<Unicorn>(); }
}
