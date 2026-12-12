#include "runtime/bounded.hpp"
#include "runtime/session.hpp"
#include "runtime/startup.hpp"

#include <algorithm>
#include <bit>
#include <stdexcept>

namespace ps5::runtime {
namespace {
using Clock = std::chrono::steady_clock;
constexpr uint64_t page = 4096;
constexpr uint64_t page_base(uint64_t pc) { return pc & ~(page - 1); }

void write_word(cpu::Engine& engine, uint64_t address, uint64_t value) {
    static_assert(std::endian::native == std::endian::little);
    engine.write(address, std::bit_cast<std::array<uint8_t, 8>>(value));
}

struct Boundaries {
    std::vector<Trap> traps;
    std::map<uint64_t, const loader::Binding*> targets;

    static bool same(const loader::SymbolIdentity& a, const loader::SymbolIdentity& b) {
        return a.module == b.module && a.abi == b.abi && a.version == b.version &&
               a.kind == b.kind && a.identifier == b.identifier;
    }

    void apply(cpu::Engine& engine, const loader::Plan& plan) {
        // Reserve typed targets before assigning any synthetic lazy slots.
        for (const auto& binding : plan.bindings) {
            if (!binding.selected || binding.selected->source != loader::ProviderSource::runtime)
                continue;
            const auto& provider = *binding.selected;
            if (provider.identity.kind != loader::SymbolKind::function ||
                binding.value != provider.address)
                throw std::runtime_error("unsupported_runtime_binding");
            auto [it, added] = targets.emplace(provider.address, &binding);
            if (!added && !same(it->second->selected->identity, provider.identity))
                throw std::runtime_error("ambiguous_trap");
        }

        // Generated segments and stack occupy one page each. Trap pages
        // can be shared with other traps, never with code or writable data.
        std::set<uint64_t> occupied{page_base(loader::Stack{}.pointer)};
        for (const auto& image : plan.modules)
            for (const auto& segment : image.module.segments)
                if (segment.memsz) occupied.insert(page_base(image.bias + segment.vaddr));

        uint64_t next = 0x71000000;
        constexpr uint64_t limit = 1ull << 47;
        for (const auto& binding : plan.bindings) {
            auto value = binding.value;
            if (binding.deferred) {
                while (next < limit) {
                    if (occupied.contains(page_base(next))) next = page_base(next) + page;
                    else if (targets.contains(next)) ++next;
                    else break;
                }
                if (next >= limit) throw std::runtime_error("trap_address_exhausted");
                value = next++;
                targets.emplace(value, &binding);
            }
            write_word(engine, binding.target, value);
        }

        std::optional<uint64_t> mapped;
        for (const auto& [pc, binding] : targets) {
            if (mapped != page_base(pc)) {
                mapped = page_base(pc);
                engine.map(*mapped, page, 5);
            }
            engine.write(pc, std::array<uint8_t, 1>{0xcc});
            traps.push_back({pc, pc + 1});
        }
    }
};

void attempt(Result& result, const loader::Reader& read, const loader::LinkOptions& options,
             Limits limits, Clock::time_point deadline) {
    auto interrupted = [&] {
        if (limits.cancel.stop_requested()) result.reason = "cancelled";
        else if (Clock::now() >= deadline) result.reason = "deadline";
        else return false;
        return true;
    };
    if (interrupted()) return;
    // Map exactly the bytes used for planning, even for a stateful reader.
    auto file = read(result.module);
    if (interrupted()) return;
    auto plan = loader::plan_typed(result.module, [&](std::string_view name) {
        return name == result.module ? file : std::nullopt;
    }, options);
    if (interrupted()) return;
    auto blockers = startup_blockers(plan);
    if (!blockers.empty()) {
        result.reason = blockers.front();
        return;
    }
    const auto& image = plan.modules.front();
    const auto& module = image.module;
    if (plan.modules.size() != 1 || module.module_kind != "elf" ||
        (module.elf_type != 2 && module.elf_type != 3) || module.tls || module.has_initializers) {
        result.reason = "unsupported_generated_abi";
        return;
    }

    if (interrupted()) return;
    auto engine = cpu::unicorn();
    result.stage = "mapping";
    for (const auto& segment : module.segments) {
        if (interrupted()) return;
        if (!segment.memsz) continue;
        auto address = image.bias + segment.vaddr;
        auto base = page_base(address);
        auto end = page_base(address + segment.memsz + page - 1);
        if (end - base > page) throw std::runtime_error("generated_segment_limit");
        engine->map(base, end - base, segment.flags);
        if (segment.filesz)
            engine->write(address, std::span(*file).subspan(segment.offset, segment.filesz));
    }
    if (interrupted()) return;
    loader::Stack stack;
    engine->map(page_base(stack.pointer), page, 6);
    engine->write(stack.pointer,
        std::bit_cast<std::array<uint8_t, sizeof(stack.words)>>(stack.words));
    if (interrupted()) return;
    Boundaries boundaries;
    boundaries.apply(*engine, plan);

    if (interrupted()) return;
    auto thread = engine->create({image.bias + module.entry, stack.pointer});
    Session session(*engine, std::array{thread}, 4, limits.max_dispatches, deadline);
    std::stop_callback cancel(limits.cancel, [&] { engine->cancel(); });
    result.stage = "ready";
    if (interrupted()) return;
    // Preserve execution evidence even if the adapter fails to save context.
    try {
        result.exit = session.dispatch(boundaries.traps).exit;
    } catch (const std::exception& error) {
        result.exit = {cpu::Reason::fault, {}, error.what()};
    }
    result.dispatches = session.ticks();
    result.executed = engine->began_execution();
    if (result.executed) result.stage = "execution";
    if (result.exit.reason != cpu::Reason::service) {
        result.reason = result.exit.detail;
        return;
    }

    // dispatch has checked the single-byte INT3 and the saved resume PC.
    // Capture the guest CALL return PC and first caller word without resuming.
    const auto& binding = *boundaries.targets.at(result.exit.trap_pc);
    result.stage = "boundary";
    result.target = binding.symbol;
    result.target_identity = binding.deferred ? binding.required : binding.selected->identity;
    result.reason = binding.deferred ? "unresolved_call" : "service_boundary";
    std::array<uint8_t, 8> bytes;
    auto rsp = result.exit.state.rsp;
    if (engine->memory().read(rsp, bytes) == cpu::CopyResult::ok)
        result.return_pc = std::bit_cast<uint64_t>(bytes);
    if (rsp <= UINT64_MAX - 8 &&
        engine->memory().read(rsp + 8, bytes) == cpu::CopyResult::ok)
        result.caller_word = std::bit_cast<uint64_t>(bytes);
}
}

Result run_generated(std::string entry, const loader::Reader& read,
                     const loader::LinkOptions& options, Limits limits) {
    using namespace std::chrono;
    auto start = Clock::now();
    Result result;
    result.module = std::move(entry);
    try {
        auto timeout = std::clamp(limits.timeout, milliseconds::zero(), milliseconds(5000));
        attempt(result, read, options, limits, start + timeout);
    } catch (const std::exception& error) {
        result.reason = error.what();
    }
    result.elapsed_us = duration_cast<microseconds>(Clock::now() - start).count();
    return result;
}
}
