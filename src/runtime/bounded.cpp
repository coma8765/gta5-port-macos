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

// Use separate RX pages for synthetic service traps. A collision with a
// segment or the stack must fail mapping, never overwrite existing code.
struct Boundaries {
    std::vector<Trap> traps;
    std::map<uint64_t, const loader::Binding*> targets;
    std::set<uint64_t> pages;

    void apply(cpu::Engine& engine, const loader::Plan& plan) {
        uint64_t unresolved = 0x71000000;
        for (const auto& binding : plan.bindings) {
            auto value = binding.value;
            if (binding.deferred || (binding.selected &&
                binding.selected->source == loader::ProviderSource::runtime)) {
                if (binding.deferred) value = unresolved++;
                else if (binding.selected->identity.kind != loader::SymbolKind::function ||
                         value != binding.selected->address)
                    throw std::runtime_error("unsupported_runtime_binding");
                if (!targets.emplace(value, &binding).second)
                    throw std::runtime_error("ambiguous_trap");
                if (pages.insert(page_base(value)).second)
                    engine.map(page_base(value), page, 5);
                engine.write(value, std::array<uint8_t, 1>{0xcc});
                traps.push_back({value, value + 1});
            }
            write_word(engine, binding.target, value);
        }
    }
};

void attempt(Result& result, const loader::Reader& read, const loader::LinkOptions& options,
             Limits limits, Clock::time_point deadline) {
    // Map exactly the bytes used for planning, even for a stateful reader.
    auto file = read(result.module);
    auto plan = loader::plan_typed(result.module, [&](std::string_view name) {
        return name == result.module ? file : std::nullopt;
    }, options);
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

    auto engine = cpu::unicorn();
    result.stage = "mapping";
    for (const auto& segment : module.segments) {
        if (!segment.memsz) continue;
        auto address = image.bias + segment.vaddr;
        auto base = page_base(address);
        auto end = page_base(address + segment.memsz + page - 1);
        if (end - base > page) throw std::runtime_error("generated_segment_limit");
        engine->map(base, end - base, segment.flags);
        if (segment.filesz)
            engine->write(address, std::span(*file).subspan(segment.offset, segment.filesz));
    }
    loader::Stack stack;
    engine->map(page_base(stack.pointer), page, 6);
    engine->write(stack.pointer,
        std::bit_cast<std::array<uint8_t, sizeof(stack.words)>>(stack.words));
    Boundaries boundaries;
    boundaries.apply(*engine, plan);

    auto thread = engine->create({image.bias + module.entry, stack.pointer});
    Session session(*engine, std::array{thread}, 4, limits.max_dispatches, deadline);
    std::stop_callback cancel(limits.cancel, [&] { engine->cancel(); });
    result.stage = "ready";
    if (limits.cancel.stop_requested()) {
        result.reason = "cancelled";
        return;
    }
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
    // Capture the caller's first stack word without resuming or dispatching a handler.
    const auto& binding = *boundaries.targets.at(result.exit.trap_pc);
    result.stage = "boundary";
    result.target = binding.symbol;
    result.reason = binding.deferred ? "unresolved_call" : "service_boundary";
    std::array<uint8_t, 8> bytes;
    auto rsp = result.exit.state.rsp;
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
        if (limits.cancel.stop_requested()) result.reason = "cancelled";
        else if (limits.timeout <= milliseconds::zero()) result.reason = "deadline";
        else attempt(result, read, options, limits, start + std::min(limits.timeout, milliseconds(5000)));
    } catch (const std::exception& error) {
        result.reason = error.what();
    }
    result.elapsed_us = duration_cast<microseconds>(Clock::now() - start).count();
    return result;
}
}
