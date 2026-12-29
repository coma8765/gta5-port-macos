#pragma once

#include "scoped_layout.hpp"
#include "services/runtime_object.hpp"
#include "services/protection.hpp"
#include "runtime/generated_startup.hpp"
#include "runtime/native_startup.hpp"

#include <cstdlib>
#include <set>

namespace ps5::runtime::live_profile {
// AnyPS5 7251c7a8 libSceJson2/Export.cpp JsonMemAllocatorVtable.
// The first four callback bytes are reserved for startup and worker exit.
inline constexpr uint64_t json_pure_virtual = callbacks + 4;
inline constexpr uint64_t json_allocator_vptr = callbacks + 0x20;

namespace scoped_detail {
inline void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

// Restrict the existing data-only protection service to one verified
// application segment. The engine independently checks every rounded page.
inline uint32_t protect_image(cpu::Engine& engine, const loader::Plan& plan, const cpu::Registers& r) {
    constexpr uint64_t mask = 0x3fff;
    const auto& image = plan.modules.front();
    check(r.rdi >= image.bias && r.rsi && r.rsi <= UINT64_MAX - mask, "invalid_image_protection");
    const auto address = r.rdi - image.bias;
    const auto bytes = (r.rsi + mask) & ~mask;
    check(std::ranges::any_of(image.module.segments, [&](const auto& s) {
        return (s.flags == 6 || (s.flags == 4 && r.rdx == 0x11)) &&
               address >= s.vaddr && bytes <= s.memsz && address - s.vaddr <= s.memsz - bytes;
    }), "invalid_image_protection");
    return services::protect_data(engine, r.rdi, r.rsi, r.rdx);
}

// Only an offer from the active catalog can grant a return instruction.
// A deferred slot, terminal service or object callback stays a stop.
inline std::set<uint64_t> callable(const loader::Plan& plan, const services::NativeObjects& objects) {
    using namespace loader;
    const auto& image = plan.modules.front();
    const auto& m = image.module;
    const auto catalog = provider_catalog(session_providers(&objects));
    std::set<uint64_t> result, writes;
    for (size_t i = 0; i < plan.bindings.size(); ++i) {
        const auto& b = plan.bindings[i];
        const auto& r = m.relocations[i];
        check(b.target == image.bias + r.vaddr && b.addend == r.addend && b.symbol_index == r.symbol &&
              std::ranges::any_of(m.segments, [&](const auto& s) {
                  return s.flags == 6 && s.memsz >= 8 && r.vaddr >= s.vaddr &&
                         r.vaddr - s.vaddr <= s.memsz - 8;
              }), "invalid_scoped_slot");
        const auto next = writes.lower_bound(b.target);
        check((next == writes.end() || *next - b.target >= 8) &&
              (next == writes.begin() || b.target - *std::prev(next) >= 8), "overlapping_relocations");
        writes.emplace_hint(next, b.target);
        // startup_blockers verified this local module ID. It has no callable provider.
        if (r.type == 16) continue;
        if (r.type == 8) {
            check(!r.plt && !r.symbol && !b.selected && b.decision == BindingDecision::relative &&
                  b.value == Relative{r.vaddr, r.addend}.value(image.bias), "invalid_relative");
            continue;
        }
        check((r.type == 1 || r.type == 6 || r.type == 7) && (r.type == 7) == r.plt &&
              (r.type == 1 || !r.addend) && r.symbol && r.symbol < m.symbols.size() &&
              m.symbols[r.symbol].name == b.symbol, "invalid_scoped_symbol");
        if (b.deferred) {
            check(!b.selected, "invalid_deferred_call");
            continue;
        }
        check(b.decision == BindingDecision::bound && scoped_value(b, &objects), "invalid_scoped_value");
        const auto& provider = *b.selected;
        const auto& id = provider.identity;
        check(id.identifier == b.symbol && b.symbol.size() == 15 && b.symbol[11] == '#' && b.symbol[13] == '#' &&
              id.abi == m.abi && id.version && !id.version->empty() && id.module == b.required.module &&
              id.abi == b.required.abi && id.identifier == b.required.identifier &&
              id.kind == b.required.kind && id.version == b.required.version &&
              std::ranges::any_of(catalog.native_dependencies, [&](const auto& dep) {
                  return dep.dependency == id.module && dep.abi == id.abi &&
                      id.version == std::to_string(dep.module_bits) + "/" + std::to_string(dep.library_bits) &&
                      std::ranges::any_of(dep.exports, [&](const auto& e) {
                          return e.address == provider.address && e.kind == id.kind &&
                                 std::string_view(b.symbol).substr(0, 11) == e.nid;
                      });
              }), "invalid_scoped_provider");
        if (id.kind == SymbolKind::data) {
            check(!r.plt, "invalid_scoped_data");
            continue;
        }
        if (!extended_terminal(b.value) &&
            std::ranges::none_of(scoped_calls, [&](auto c) { return c.pc == b.value && c.terminal; }))
            result.insert(b.value);
    }
    return result;
}
}

// A fresh engine owns every mapping. Discard it on any error. The plan must
// outlive PreparedStartup, which borrows bindings for the service dispatcher.
inline PreparedStartup prepare_scoped_entry(cpu::Engine& engine, const loader::Plan& plan,
                                           std::span<const uint8_t> elf,
                                           const services::NativeObjects& objects,
                                           StartupHeap arenas = StartupHeap::extended) {
    using scoped_detail::check;
    const auto process = verify_native_process(plan, elf, {
        .indirect_environment = true, .eager_environment = true,
        .callback_load = true, .tls_resolver = scoped_tls_trap});
    const auto& image = plan.modules.front();
    const auto& m = image.module;
    constexpr uint64_t limit = 1ull << 47;
    check(image.bias < limit && m.symbol_error.empty() && !m.versioned, "unsupported_scoped_image");
    check(!image.name.empty() && image.name.size() <= page - 64 && image.name.find('\0') == image.name.npos,
          "native_argument_invalid");
    check(!objects.traps().empty() && objects.traps().begin()->first == object_base + 3 * page,
          "invalid_scoped_object_base");

    std::map<uint64_t, uint64_t> ranges;
    auto reserve = [&](uint64_t start, uint64_t end, const char* = nullptr) {
        const auto next = ranges.lower_bound(start);
        check((next == ranges.end() || next->first >= end) &&
              (next == ranges.begin() || std::prev(next)->second <= start), "scoped_mapping_overlap");
        ranges.emplace_hint(next, start, end);
    };
    const bool needs_locale = scoped_detail::needs_locale(plan);
    scoped_detail::reserve_runtime(arenas, process.tls.pages, needs_locale, reserve);
    uint64_t budget = 256u << 20;
    uint64_t tail = 0;
    for (const auto& s : m.segments) {
        if (!s.memsz) continue;
        check(s.vaddr < limit - image.bias && s.memsz <= limit - image.bias - s.vaddr &&
              s.filesz <= s.memsz && s.offset <= elf.size() && s.filesz <= elf.size() - s.offset &&
              (!s.align || (std::has_single_bit(s.align) && !(image.bias % s.align))), "invalid_scoped_segment");
        const auto start = image.bias + s.vaddr, end = start + s.memsz;
        if (!s.flags) {
            reserve(start, end);
            continue;
        }
        check(!(start % page) && (s.flags == 1 || s.flags == 4 || s.flags == 5 || s.flags == 6),
              "unsupported_scoped_permissions");
        const auto rounded = scoped_detail::segment_end(image, s, tail);
        check(rounded - start <= budget, "scoped_mapping_limit");
        budget -= rounded - start;
        reserve(start, rounded);
    }
    const auto prefix = process.environment;
    const auto returns = scoped_detail::callable(plan, objects);
    const auto init = std::ranges::find(plan.bindings, prefix.slot, &loader::Binding::target);
    check(init != plan.bindings.end() && (init->type == 7 || init->type == 6) &&
          !init->deferred && init->required.module == "libc.prx" && init->symbol.starts_with("bzQExy189ZI#") &&
          init->required.kind == loader::SymbolKind::function && returns.contains(init->value),
          "invalid_scoped_init_env");
    const bool needs_defaults = std::ranges::any_of(scoped_detail::defaults_traps,
        [&](auto trap) { return returns.contains(trap); });
    if (needs_defaults) scoped_detail::reserve_defaults(reserve);
    for (const auto& s : m.segments) {
        if (!s.flags || !s.memsz) continue;
        const auto start = image.bias + s.vaddr, end = start + s.memsz;
        const auto extent = (end == tail ? end : (end + page - 1) & ~(page - 1)) - start;
        map_startup_segment(engine, start, s, elf, extent);
    }

    objects.map(engine);
    if (needs_locale) map_locale_tables(engine);
    if (needs_defaults) services::ScopedAgc::map(engine);
    engine.map(scoped_errno_address, page, 6);
    engine.write(scoped_errno_address, std::array<uint8_t, 4>{});
    std::array<uint8_t, 8> canary;
    arc4random_buf(canary.data(), canary.size());
    engine.map(guard, page, 4);
    engine.write(guard, canary);
    PreparedStartup startup;
    startup.origin = gpu::Origin::live;
    auto verified = objects.addresses();
    verified.push_back(guard);
    relocate(engine, plan, startup, verified, scoped_tls_trap);
    services::verify_runtime_objects(engine.memory(), plan);
    // Multiple slots may share one trap. Keep the exact CRT slot for the
    // first-call check even when another alias appears later in the plan.
    startup.targets.at(init->value) = &*init;
    startup.init_env = InitEnv{init->value, prefix.resume_pc};
    for (const auto pc : returns) {
        check(startup.targets.contains(pc) && !startup.targets.contains(pc + 1) && pc % page != page - 1,
              "scoped_trap_collision");
        engine.write(pc + 1, std::array<uint8_t, 1>{0xc3});
    }
    install_native_process(engine, process, top, scoped_stack_size, callbacks, startup);
    engine.write(json_pure_virtual, std::array<uint8_t, 1>{0xcc});
    std::array<uint64_t, 8> table{};
    std::fill(table.begin() + 2, table.end(), json_pure_virtual);
    engine.write(json_allocator_vptr - 16, std::bit_cast<std::array<uint8_t, sizeof(table)>>(table));
    return startup;
}
}
