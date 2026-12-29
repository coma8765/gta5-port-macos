#pragma once
#include "scoped_validation_class.hpp"
#include "services/apr_read_budget.hpp"
#include "gpu/commands.hpp"
#include "runtime/worker_evidence.hpp"
#include "ps5/cpu.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <map>
#include <optional>
#include <ostream>
#include <sstream>

namespace ps5::runtime::live_profile {
// Per execution pass. No guest reads, host handles or borrowed loader strings.
// One extra slot keeps the failing attempt separate from the previous 256.
class ScopedValidation {
    static constexpr size_t capacity = 256;
    struct Call {
        uint64_t event, guest_pc, trap_pc, caller, result;
        std::array<uint64_t, 6> args;
        unsigned thread;
        char nid[11], module[64];
        uint8_t nid_bytes, module_bytes;
        bool returned, rejected, caller_known;
    };
    std::array<Call, capacity + 1> calls{};
    size_t next{}, count{};
    bool active{};
    std::optional<Call> last_error;
    std::optional<unsigned> thread;
    uint64_t rip{}, trap{};
    std::optional<uint64_t> fault;

    // Bit order covers every GPR in cpu::Registers. Only one private baseline
    // per live slot. The ring retains endpoint relationships, never raw banks.
    using Bank = std::array<uint64_t, 10>;
    struct Masks {
        unsigned changed{}, zero{}, decrement{};
        void compare(unsigned bit, uint64_t before, uint64_t now) {
            if (before != now) changed |= bit;
            if (!now) zero |= bit;
            if (before && before - 1 == now) decrement |= bit;
        }
    };
    using Preserved = std::array<uint64_t, 5>;
    struct Relations {
        std::optional<uint64_t> previous;
        Masks full, low;

        void compare(const auto& before, const auto& now) {
            for (size_t i = 0; i < now.size(); ++i) {
                full.compare(1u << i, before[i], now[i]);
                low.compare(1u << i, uint32_t(before[i]), uint32_t(now[i]));
            }
        }
    };
    struct Observation {
        uint64_t event, services, local_services, pc, trap;
        const char* kind;
        std::optional<uint64_t> caller, sleep_us, ticks;
        std::string_view source{"unavailable"};
        Relations ordinary{};
        std::optional<Relations> preserved{};
    };
    struct Worker {
        std::array<Observation, 32> ring{};
        uint64_t seen{}, completed{};
        Bank bank{};
        std::optional<Preserved> preserved;
        std::optional<uint64_t> baseline;
        Observation& latest() { return ring[(seen - 1) % ring.size()]; }
    };
    // The scheduler bounds live slots. Discard retired generations before reuse.
    std::map<unsigned, Worker> workers;
    Worker* selected{};

    static void number(std::ostream& out, std::optional<uint64_t> value) {
        if (value) out << *value;
        else out << "null";
    }

    static void write_masks(std::ostream& out, const Masks& m, bool comparable) {
        out << R"({"zero":)" << m.zero << R"(,"changed":)";
        number(out, comparable ? std::optional{m.changed} : std::nullopt);
        out << R"(,"decrement":)";
        number(out, comparable ? std::optional{m.decrement} : std::nullopt);
        out << '}';
    }

    static void write_relations(std::ostream& out, const Relations& bank) {
        out << R"({"previous_event":)";
        number(out, bank.previous);
        out << R"(,"u64":)";
        write_masks(out, bank.full, bank.previous.has_value());
        out << R"(,"u32":)";
        write_masks(out, bank.low, bank.previous.has_value());
        out << '}';
    }

    void write_worker(std::ostream& out) const {
        const auto& w = *selected;
        const auto first = w.seen > w.ring.size() ? w.seen - w.ring.size() : 0;
        out << R"(,"gpr_order":["rax","rcx","rdx","rsp","rbp","rsi","rdi","r8","r9","r11"])";
        out << R"(,"preserved_order":["rbx","r12","r13","r14","r15"])";
        out << R"(,"worker_evicted":)" << first << R"(,"worker_history":[)";
        for (auto i = first; i < w.seen; ++i) {
            const auto& row = w.ring[i % w.ring.size()];
            if (i != first) out << ',';
            out << R"({"event":)" << row.event << R"(,"service_count":)" << row.services
                << R"(,"worker_services":)" << row.local_services << R"(,"kind":")" << row.kind
                << R"(","guest_pc":)" << row.pc << R"(,"trap_pc":)" << row.trap << R"(,"return_pc":)";
            number(out, row.caller);
            out << R"(,"sleep_us":)";
            number(out, row.sleep_us);
            out << R"(,"ticks":)";
            number(out, row.ticks);
            out << R"(,"gpr_source":")" << row.source << R"(","gpr":)";
            if (row.source == "fresh") write_relations(out, row.ordinary);
            else out << "null";
            out << R"(,"preserved":)";
            if (row.preserved) write_relations(out, *row.preserved);
            else out << "null";
            out << '}';
        }
        out << ']';
    }

    static void quote(std::ostream& out, std::string_view value) {
        out << '"';
        constexpr char hex[] = "0123456789abcdef";
        for (unsigned char c : value) {
            if (c >= 32 && c < 127 && c != '"' && c != '\\') out << c;
            else out << "\\u00" << hex[c >> 4] << hex[c & 15];
        }
        out << '"';
    }

    // Explain only checks whose ABI is known. Do not dereference pointers
    // from earlier events, since those mappings may already have changed.
    static std::string_view finding(const Call& c, std::string_view nid) {
        const auto [a,b,n,d,e,f] = c.args;
        if (nid == "6UgtwV+0zb4" || nid == "OxhIB8LB-PQ" || nid == "Jmi+9w9u0E4") {
            if (!a) return "null_thread_output";
            if (!n) return "null_thread_entry";
            if (b && (a < b ? b-a : a-b) < 8) return "overlapping_thread_slots";
        }
        if (nid == "L-Q3LEjIbgA") {
            if (!a) return "null_mapping_output";
            if (!b || b % 0x4000 || e % 0x4000) return "invalid_direct_mapping_range";
            if (f && (f < 0x4000 || !std::has_single_bit(f))) return "invalid_mapping_alignment";
        }
        if (nid == "2SKEx6bSq-4") {
            if (!a) return "null_batch_entries";
            if (uint32_t(b) > 8192) return "scoped_batch_limit";
        }
        if (n && (nid == "Q3VBxCXhUHs" || nid == "+P6FRGH4LfA" || nid == "8zTFvBIAIN8")) {
            if (!a || n-1 > UINT64_MAX-a) return "invalid_destination_range";
            if (nid != "8zTFvBIAIN8" && (!b || n-1 > UINT64_MAX-b)) return "invalid_source_range";
            if (nid == "Q3VBxCXhUHs" && (a < b ? b-a : a-b) < n) return "overlapping_memcpy";
        }
        return {};
    }

    static void write_call(std::ostream& out, const Call& c, bool failing = false) {
        const std::string_view nid(c.nid, c.nid_bytes);
        out << R"({"event":)" << c.event << R"(,"thread":)" << c.thread << R"(,"nid":)";
        quote(out, nid);
        out << R"(,"module":)";
        quote(out, {c.module, c.module_bytes});
        if (auto name = validation_service(nid); !name.empty()) out << R"(,"service":")" << name << '"';
        out << R"(,"guest_pc":)" << c.guest_pc << R"(,"trap_pc":)" << c.trap_pc << R"(,"return_pc":)";
        if (c.caller_known) out << c.caller;
        else out << "null";
        out << R"(,"args":[)";
        for (size_t i = 0; i < c.args.size(); ++i) out << (i ? "," : "") << c.args[i];
        out << R"(],"result":)";
        if (c.returned) out << c.result;
        else out << "null";
        out << R"(,"status":")" << (failing ? "failed" : c.rejected ? "provider_error" :
                                    c.returned ? "returned" : "no_direct_return") << '"';
        if (auto issue = finding(c, nid); !issue.empty()) out << R"(,"finding":")" << issue << '"';
        out << '}';
    }

    void finish() {
        if (++next == calls.size()) next = 0;
        if (count < capacity) ++count;
        active = false;
    }
public:
    WorkerEvidence lifecycle;
    std::optional<services::AprReadBudgetError> apr_read_budget;

    // A park, guest callback or thread exit may leave without a direct
    // return. Keep the attempt, without inventing an RAX value.
    void boundary() {
        if (active) finish();
        selected = nullptr;
        thread.reset();
        fault.reset();
    }
    // A timer can return a saved import after a different worker spent a
    // quantum. Inspect only the scheduler's last owner and dispatch count
    // through its existing visitor, without serializing or changing state.
    static bool dispatched(auto& session, unsigned before, unsigned id) {
        bool ran = false;
        auto inspect = [&](const auto&, const auto&, const auto&, const auto&,
                           const std::optional<unsigned>& owner, const cpu::Registers&,
                           unsigned, unsigned ticks) {
            ran = ticks != before && owner == id;
        };
        session.checkpoint_dispatch(inspect);
        return ran;
    }
    // Only the paused owner knows whether a complete bank is available.
    // A saved import can refer to a different dispatch, so never sample it.
    static std::optional<Preserved> sample_preserved(const auto& engine, unsigned id,
                                                     const cpu::Exit& exit, bool dispatched) {
        if (!dispatched || (exit.reason != cpu::Reason::service && exit.reason != cpu::Reason::fault))
            return {};
        try {
            if (const auto r = engine.observe_preserved_gprs(id))
                return Preserved{r->rbx, r->r12, r->r13, r->r14, r->r15};
        } catch (const std::exception&) {
            // A diagnostic read failure must not replace the guest outcome.
        }
        return {};
    }
    void select(unsigned id, const cpu::Exit& exit, uint64_t event, uint64_t services, bool dispatched,
                std::optional<Preserved> preserved = {}) {
        thread = id;
        rip = exit.state.rip;
        trap = exit.trap_pc;
        fault = exit.fault_address;
        selected = &workers[id];
        ++selected->seen;
        auto& row = selected->latest();
        row = {event, services, selected->completed, rip, trap,
               exit.reason == cpu::Reason::fault ? "fault" : "dispatch", {}, {}, {}};
        // Session cancellation can carry another thread's last state.
        if (exit.reason != cpu::Reason::service && exit.reason != cpu::Reason::fault) {
            selected->baseline.reset();
            selected->preserved.reset();
            return;
        }
        if (!dispatched) {
            row.source = "saved";
            return;
        }
        // Both checked backends publish the complete exposed bank on these
        // exits, including the lazy register overlay. No engine reads here.
        const auto& r = exit.state;
        const Bank now{r.rax, r.rcx, r.rdx, r.rsp, r.rbp, r.rsi, r.rdi, r.r8, r.r9, r.r11};
        row.source = "fresh";
        row.ordinary.previous = selected->baseline;
        row.ordinary.compare(selected->bank, now);
        if (preserved) {
            auto& extra = row.preserved.emplace();
            if (selected->preserved) extra.previous = selected->baseline;
            extra.compare(selected->preserved.value_or(*preserved), *preserved);
        }
        selected->preserved = preserved;
        selected->bank = now;
        selected->baseline = event;
    }
    void completed() {
        if (selected) ++selected->completed;
    }
    void retired() {
        selected = nullptr;
        workers.erase(*thread);
    }
    void sleep(uint32_t us, bool parked) {
        auto& row = selected->latest();
        row.sleep_us = us;
        // A nonzero delay returns directly only on retry of the saved import.
        row.kind = parked ? "sleep_park" : us ? "sleep_resume" : "sleep_immediate";
    }
    void begin(uint64_t event, const cpu::Registers& r, std::string_view nid, std::string_view module) {
        auto& c = calls[next];
        c.event = event;
        c.thread = *thread;
        c.guest_pc = rip;
        c.trap_pc = trap;
        c.args = {r.rdi, r.rsi, r.rdx, r.rcx, r.r8, r.r9};
        c.nid_bytes = std::min(nid.size(), sizeof(c.nid));
        c.module_bytes = std::min(module.size(), sizeof(c.module));
        if (c.nid_bytes) std::memcpy(c.nid, nid.data(), c.nid_bytes);
        if (c.module_bytes) std::memcpy(c.module, module.data(), c.module_bytes);
        c.caller_known = c.returned = c.rejected = false;
        active = true;
    }
    void caller(uint64_t address) {
        selected->latest().caller = address;
        calls[next].caller = address;
        calls[next].caller_known = true;
    }
    // Only call at sites with a known zero-on-success contract.
    void provider_error() { calls[next].rejected = true; }
    void returned(uint64_t result) {
        auto& c = calls[next];
        c.returned = true;
        c.result = result;
        const std::string_view nid(c.nid, c.nid_bytes);
        if (std::string_view(c.module, c.module_bytes) == "libkernel.prx" &&
            (nid == "-2IRUCO--PM" || nid == "fgxnMeTNUtY")) {
            auto& row = selected->latest();
            row.kind = nid == "-2IRUCO--PM" ? "read_tsc" : "process_counter";
            row.ticks = result;
        }
        if (c.rejected) last_error = c;
        finish();
    }

    void report(std::ostream& sink, std::string_view reason, uint64_t event, uint64_t services,
                const gpu::Error* gpu_error = nullptr) const {
        std::ostringstream out;
        out << R"({"type":"runtime_validation","version":1,"reason":)";
        quote(out, reason);
        out << R"(,"category":")" << validation_category(reason)
            << R"(","event":)" << event << R"(,"service_count":)" << services;
        lifecycle.report(out);
        if (thread) out << R"(,"thread":)" << *thread << R"(,"guest_pc":)" << rip << R"(,"trap_pc":)" << trap;
        if (fault) out << R"(,"fault_address":)" << *fault;
        if (selected) write_worker(out);
        if (apr_read_budget && reason == apr_read_budget->what()) {
            const auto& read = *apr_read_budget;
            out << R"(,"apr_read_budget":{"ordinal":)" << read.ordinal
                << R"(,"requested_bytes":)" << read.requested
                << R"(,"remaining_bytes":)" << read.remaining
                << R"(,"limit_bytes":)" << read.limit << '}';
        }
        if (gpu_error) {
            out << R"(,"gpu":{"offset":)" << gpu_error->offset << R"(,"address":)" << gpu_error->address
                << R"(,"bytes":)" << gpu_error->bytes;
            if (gpu_error->operation) out << R"(,"operation":)" << *gpu_error->operation;
            if (gpu_error->stage) {
                out << R"(,"stage":)";
                quote(out, gpu_error->stage);
            }
            out << '}';
        }
        out << R"(,"current":)";
        if (active) write_call(out, calls[next], true);
        else out << "null";
        out << R"(,"last_provider_error":)";
        if (last_error) write_call(out, *last_error);
        else out << "null";
        out << R"(,"history":[)";
        for (size_t i = 0; i < count; ++i) {
            if (i) out << ',';
            write_call(out, calls[(next + calls.size() - count + i) % calls.size()]);
        }
        out << "]}\n";
        sink << out.str();
    }
};
}
