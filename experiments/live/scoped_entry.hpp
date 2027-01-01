#pragma once

#include "provider_catalog.hpp"
#include "startup_mapping.hpp"
#include "loader/internal.hpp"
#include "services/runtime_object.hpp"
#include "services/protection.hpp"
#include "services/scoped_map.hpp"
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

inline uint32_t protect_memory(cpu::Engine& engine, const loader::Plan& plan,
                               const services::ScopedMap& mappings, const services::ScopedDirect& direct,
                               const cpu::Registers& r) {
    if (mappings.unchanged_protection(direct, r.rdi, r.rsi, r.rdx)) return 0;

    // Only a verified application data segment can change permissions.
    // The engine independently checks every rounded page.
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

inline bool same_identity(const loader::SymbolIdentity& a, const loader::SymbolIdentity& b) {
    return a.module == b.module && a.abi == b.abi && a.version == b.version &&
           a.identifier == b.identifier && a.kind == b.kind;
}

// The loader translates each importer's suffix to a specific guest export.
// Guest code retains its original mapping and never receives a runtime RET.
inline bool guest_value(const loader::Binding& b, const loader::ScopedOffers& offers) {
    const auto found = offers.guest.find(b.symbol);
    if (found == offers.guest.end()) return false;
    const auto& [owner, offered] = found->second;
    return offered.identity.kind == loader::SymbolKind::function && owner->name == b.provider &&
           same_identity(b.selected->identity, offered.identity) &&
           b.selected->address == offered.address && !b.addend && b.value == offered.address &&
           std::ranges::any_of(owner->module.segments, [&](const auto& s) {
               const auto start = owner->bias + s.vaddr;
               return (s.flags & 3) == 1 && b.value >= start && b.value - start < s.filesz;
           });
}

inline bool runtime_offer(const loader::Binding& b, const loader::LinkOptions& catalog,
                          const loader::ScopedOffers* offers) {
    const auto& provider = *b.selected;
    const auto& id = provider.identity;
    if (offers) {
        return b.provider == "runtime" && std::ranges::any_of(offers->runtime.providers, [&](const auto& p) {
            return p.address == provider.address && same_identity(id, p.identity);
        });
    }
    return std::ranges::any_of(catalog.native_dependencies, [&](const auto& dep) {
        return dep.dependency == id.module && dep.abi == id.abi &&
               id.version == std::to_string(dep.module_bits) + "/" + std::to_string(dep.library_bits) &&
               std::ranges::any_of(dep.exports, [&](const auto& e) {
                   return e.address == provider.address && e.kind == id.kind &&
                          std::string_view(b.symbol).substr(0, 11) == e.nid;
               });
    });
}

inline void check_imports(const loader::Mapping& image, std::span<const loader::Binding> bindings,
                          const services::NativeObjects& objects, const loader::LinkOptions& catalog,
                          const loader::ScopedOffers* offers, std::set<uint64_t>& writes,
                          std::set<uint64_t>& result) {
    using namespace loader;
    const auto& m = image.module;
    for (size_t i = 0; i < bindings.size(); ++i) {
        const auto& b = bindings[i];
        const auto& r = m.relocations[i];
        check(b.module == image.name && b.target == image.bias + r.vaddr &&
              b.addend == r.addend && b.symbol_index == r.symbol &&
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
              !m.symbols[r.symbol].section && m.symbols[r.symbol].name == b.symbol, "invalid_scoped_symbol");
        if (b.deferred) {
            check(!b.selected, "invalid_deferred_call");
            continue;
        }
        check(b.decision == BindingDecision::bound && b.selected, "invalid_scoped_value");
        const auto& provider = *b.selected;
        const auto& id = provider.identity;
        check(id.identifier == b.symbol && b.symbol.size() == 15 && b.symbol[11] == '#' && b.symbol[13] == '#' &&
              id.abi == m.abi && id.version && !id.version->empty() && same_identity(id, b.required),
              "invalid_scoped_provider");
        if (id.kind == SymbolKind::data) check(!r.plt, "invalid_scoped_data");
        if (provider.source == ProviderSource::guest) {
            check(offers && guest_value(b, *offers), "invalid_scoped_guest_provider");
            continue;
        }
        check(scoped_value(b, &objects), "invalid_scoped_value");
        check(runtime_offer(b, catalog, offers), "invalid_scoped_provider");
        if (id.kind == SymbolKind::function) result.insert(b.value);
    }
}

// A checked cleanup resumes through the same guest trampoline as a throw.
// Without a bound throw, _Unwind_Resume remains a terminal service.
inline bool returning(uint64_t pc, const loader::Plan* plan = nullptr) {
    return !extended_terminal(pc, plan) &&
           std::ranges::none_of(scoped_calls, [pc, plan](auto c) {
               return c.pc == pc && c.terminal &&
                      !(c.nid == services::unwind_resume_nid && has_guest_throw(plan));
           });
}

// __udivti3 returns RDX:RAX. Use the ordinary service scratch register
// for the high word, then publish it in guest code on every launch path.
inline constexpr uint8_t divide_stub[]{0xcc, 0x4c, 0x89, 0xda, 0xc3}; // int3; mov rdx,r11; ret
inline std::span<const uint8_t> service_stub(uint64_t pc, const loader::Plan* plan = nullptr) {
    static constexpr uint8_t normal[]{0xcc, 0xc3}, terminal[]{0xcc, 0};
    if (pc == scoped_divide_trap) return divide_stub;
    return returning(pc, plan) ? std::span(normal) : std::span(terminal);
}

inline bool service_fits(const auto& occupied, uint64_t pc, size_t size) {
    auto next = occupied.upper_bound(pc);
    if (next != occupied.end() && next->first - pc < size) return false;
    auto it = occupied.lower_bound(pc);
    if (it == occupied.begin()) return true;
    const auto prior = std::prev(it)->first;
    return pc - prior >= (prior == scoped_divide_trap ? sizeof(divide_stub) : 2);
}

inline std::set<uint64_t> verified_traps(const loader::Plan& plan, const services::NativeObjects& objects,
                                         loader::PluginResidents resident = {}) {
    using namespace loader;
    const auto catalog = session_catalog(&objects);
    std::set<uint64_t> result, writes;
    std::map<uint64_t, const NativeExport*> addresses;
    std::span<const Binding> remaining = plan.bindings;
    const bool multi = resident || plan.modules.size() > 1;
    for (const auto& image : plan.modules) {
        // Each ELF has its own local IDs. Require the same qualified catalog
        // export across images before allowing them to share a trap.
        ScopedOffers offers;
        if (multi) {
            const auto& tags = image.native_imports;
            for (const auto& ref : tags.symbols)
                check(tags.modules.contains(ref.module) && tags.libraries.contains(ref.library) &&
                      ref.symbol_index < image.module.symbols.size(), "invalid_native_tags");
            check(qualify_scoped(plan, image, tags, catalog, offers, addresses, resident).empty(),
                  "invalid_scoped_provider");
        }
        const auto n = image.module.relocations.size();
        check(n <= remaining.size(), "incomplete_bindings");
        check_imports(image, remaining.first(n), objects, catalog, multi ? &offers : nullptr, writes, result);
        remaining = remaining.subspan(n);
    }
    check(remaining.empty(), "binding_mismatch");
    return result;
}
}

// A fresh engine owns every mapping. Discard it on any error. The plan must
// outlive PreparedStartup, which borrows bindings for the service dispatcher.
inline PreparedStartup prepare_scoped_entry(cpu::Engine& engine, const loader::Plan& plan,
                                           std::span<const uint8_t> elf,
                                           const services::NativeObjects& objects,
                                           StartupHeap arenas = StartupHeap::extended,
                                           const NativeDependencies* dependencies = nullptr,
                                           const std::array<uint8_t, 8>* replay_guard = nullptr) {
    using scoped_detail::check;
    const auto process = verify_native_process(plan, elf, {
        .indirect_environment = true, .eager_environment = true,
        .callback_load = true, .tls_resolver = scoped_tls_trap}, dependencies);
    const auto& image = plan.modules.front();
    constexpr uint64_t limit = 1ull << 47;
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
    // Check all pages against a single budget and reservation map before
    // installing any of them. Partial writable tails are local to each ELF.
    struct Load {
        const loader::Segment& segment;
        std::span<const uint8_t> file;
        uint64_t start, extent;
    };
    std::vector<Load> loads;
    uint64_t budget = 256u << 20;
    for (const auto& module : process.images) {
        const auto& m = module.module;
        check(module.bias < limit && m.symbol_error.empty() && !m.versioned, "unsupported_scoped_image");
        const auto file = &module == &image ? elf : std::span<const uint8_t>(dependencies->at(module.name));
        uint64_t tail = 0;
        for (const auto& s : m.segments) {
            if (!s.memsz) continue;
            check(s.vaddr < limit - module.bias && s.memsz <= limit - module.bias - s.vaddr &&
                  s.filesz <= s.memsz && s.offset <= file.size() && s.filesz <= file.size() - s.offset &&
                  (!s.align || (std::has_single_bit(s.align) && !(module.bias % s.align))), "invalid_scoped_segment");
            const auto start = module.bias + s.vaddr;
            if (!s.flags) {
                reserve(start, start + s.memsz);
                continue;
            }
            check(!(start % page) && (s.flags == 1 || s.flags == 4 || s.flags == 5 || s.flags == 6),
                  "unsupported_scoped_permissions");
            const auto end = loader::segment_end(module, s, tail);
            check(end - start <= budget, "scoped_mapping_limit");
            budget -= end - start;
            reserve(start, end);
            loads.push_back({s, file, start, end - start});
        }
    }
    const auto prefix = process.environment;
    const auto service_traps = scoped_detail::verified_traps(plan, objects);
    const auto init = std::ranges::find(plan.bindings, prefix.slot, &loader::Binding::target);
    check(init != plan.bindings.end() && (init->type == 7 || init->type == 6) &&
          !init->deferred && init->required.module == "libc.prx" && init->symbol.starts_with("bzQExy189ZI#") &&
          init->required.kind == loader::SymbolKind::function && service_traps.contains(init->value) &&
          scoped_detail::returning(init->value),
          "invalid_scoped_init_env");
    const bool needs_defaults = std::ranges::any_of(scoped_detail::defaults_traps,
        [&](auto trap) { return service_traps.contains(trap) && scoped_detail::returning(trap); });
    if (needs_defaults) scoped_detail::reserve_defaults(reserve);
    for (const auto& load : loads)
        map_startup_segment(engine, load.start, load.segment, load.file, load.extent);

    objects.map(engine);
    if (needs_locale) map_locale_tables(engine);
    if (needs_defaults) services::ScopedAgc::map(engine);
    engine.map(scoped_errno_address, page, 6);
    engine.write(scoped_errno_address, std::array<uint8_t, 4>{});
    std::array<uint8_t, 8> canary;
    if (replay_guard) canary = *replay_guard;
    else arc4random_buf(canary.data(), canary.size());
    engine.map(guard, page, 4);
    engine.write(guard, canary);
    PreparedStartup startup;
    startup.origin = gpu::Origin::live;
    auto verified = objects.addresses();
    verified.push_back(guard);
    relocate(engine, plan, startup, verified, scoped_tls_trap, &service_traps);
    services::verify_runtime_objects(engine.memory(), plan);
    // The last step is the main CRT's own DT_INIT.
    if (process.initializers.size() > 1)
        startup.constructors = startup_constructors(engine, plan,
            std::span(process.initializers).first(process.initializers.size() - 1));
    // Multiple slots may share one trap. Keep the exact CRT slot for the
    // first-call check even when another alias appears later in the plan.
    startup.targets.at(init->value) = &*init;
    startup.init_env = InitEnv{init->value, prefix.resume_pc};
    for (const auto pc : service_traps) {
        if (!scoped_detail::returning(pc, &plan)) continue;
        const auto code = scoped_detail::service_stub(pc, &plan);
        check(startup.targets.contains(pc) && scoped_detail::service_fits(startup.targets, pc, code.size()) &&
              pc % page <= page - code.size(), "scoped_trap_collision");
        engine.write(pc + 1, code.subspan(1));
    }
    install_native_process(engine, process, top, scoped_stack_size, callbacks, startup);
    engine.write(json_pure_virtual, std::array<uint8_t, 1>{0xcc});
    std::array<uint64_t, 8> table{};
    std::fill(table.begin() + 2, table.end(), json_pure_virtual);
    engine.write(json_allocator_vptr - 16, std::bit_cast<std::array<uint8_t, sizeof(table)>>(table));
    return startup;
}
}
