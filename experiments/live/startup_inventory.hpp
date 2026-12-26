#pragma once

#include "scoped_providers.hpp"
#include "runtime/module_read.hpp"
#include "loader/relocation_inventory.hpp"
#include "runtime/startup.hpp"

#include <iostream>
#include <set>

namespace ps5::runtime::live_profile {
// Inspect the same entry and libc snapshot throughout this pass. Unlike
// --compare, extended data imports require a supported application libc ELF.
inline int startup_inventory(const char* source) {
    using namespace loader;
    auto tree = content::open_tree(source);
    const auto entry = content::describe(*tree).entry;
    uint64_t remaining = module_read_budget;
    constexpr std::string_view path = "sce_module/libc.prx";
    auto image = read_planned_module(*tree, entry, remaining);
    if (!image) throw std::runtime_error("missing_entry");
    NativeImports imports;
    count_relocations(*image, imports);
    if (!imports.valid) throw std::runtime_error("invalid_native_tags");
    const bool extended = std::ranges::any_of(imports.symbols, [&](const auto& ref) {
        return ref.type == 1 && imports.modules.at(ref.module).dependency == "libc.prx" &&
               ref.nid != "P330P3dFF68";
    });
    std::optional<content::Bytes> libc;
    std::optional<services::NativeObjects> backing;
    if (extended) {
        libc = read_planned_module(*tree, path, remaining);
        if (!libc) throw std::runtime_error("missing_native_libc");
        backing.emplace(*libc, object_base);
    }
    const auto* objects = backing ? &*backing : nullptr;
    // Prefer the existing exact contract for its full dependency set. Never
    // retry a failed scoped qualification against a less restrictive policy.
    auto options = profile(Through::launch, true, true, true);
    const bool exact = !extended && imports.modules.size() == options.native_dependencies.size() &&
        imports.libraries.size() == imports.modules.size() &&
        std::ranges::all_of(options.native_dependencies, [&](const auto& dep) {
            return std::ranges::any_of(imports.modules, [&](const auto& item) {
                return item.second.dependency == dep.dependency;
            });
        });
    if (!exact) options = scoped_profile(objects);
    auto plan = plan_typed(entry, [&](std::string_view name) -> std::optional<content::Bytes> {
        if (name == entry) return std::move(image);
        if (extended && name == path) return std::move(libc);
        return read_planned_module(*tree, name, remaining);
    }, options);
    auto issues = startup_blockers(plan);
    if (plan.modules.size() != 1) throw std::runtime_error("invalid_scoped_image");
    const auto& main = plan.modules.front();
    const auto& m = main.module;
    if (m.elf_type != 0xfe10 || m.relocations.size() != plan.bindings.size())
        throw std::runtime_error("incomplete_scoped_plan");
    std::set<uint32_t> eager, unresolved, data, functions, stops;
    const auto* flag = std::getenv("PS5_IMPORT_REPORT");
    const bool report = flag && std::string_view(flag) == "1";
    size_t deferred = 0, rejected = 0, bound = 0;
    for (size_t i = 0; i < m.relocations.size(); ++i) {
        const auto& r = m.relocations[i];
        const auto& b = plan.bindings[i];
        if (report && r.symbol) {
            for (const auto& ref : imports.symbols) {
                if (ref.symbol_index != r.symbol) continue;
                auto& mod = imports.modules.at(ref.module);
                auto& lib = imports.libraries.at(ref.library);
                const bool terminal = std::ranges::any_of(scoped_calls, [&](auto c) {
                    return c.terminal && c.pc == b.value;
                });
                std::cerr << "IMPORT " << r.symbol << ' ' << mod.dependency << ' ' << lib.name
                          << ' ' << ref.nid << ' ' << unsigned(ref.type) << ' '
                          << (b.deferred ? "deferred" : terminal ? "terminal" :
                              b.decision == BindingDecision::bound ? "bound" : "rejected")
                          << ' ' << mod.version << ' ' << lib.version << '\n';
            }
        }
        if (b.decision == BindingDecision::rejected) ++rejected;
        if (b.deferred) ++deferred;
        if (!r.symbol || r.symbol >= m.symbols.size() || m.symbols[r.symbol].section ||
            (r.plt && r.type == 7 && !m.bind_now)) continue;
        eager.insert(r.symbol);
        if (b.decision != BindingDecision::bound || !scoped_value(b, objects)) {
            unresolved.insert(r.symbol);
            continue;
        }
        ++bound;
        if (b.selected->identity.kind == SymbolKind::data) data.insert(r.symbol);
        else if (std::ranges::any_of(scoped_calls, [&](auto call) {
            return call.terminal && call.pc == b.value;
        })) stops.insert(r.symbol);
        else functions.insert(r.symbol);
    }
    for (auto index : unresolved) {
        data.erase(index);
        functions.erase(index);
        stops.erase(index);
    }
    // Counts describe addresses only. Even a fully matched entry does not
    // establish dependency initialization, callable behavior or guest execution.
    std::cout << R"({"executed":false,"profile":")" << (exact ? "exact" : "scoped")
              << R"(","eager":)" << eager.size()
              << R"(,"data":)" << data.size() << R"(,"functions":)" << functions.size()
              << R"(,"terminal":)" << stops.size() << R"(,"unresolved":)" << unresolved.size()
              << R"(,"eager_slots":)" << bound << R"(,"deferred_slots":)" << deferred
              << R"(,"rejected_slots":)" << rejected << R"(,"startup_issues":)" << issues.size()
              << R"(,"unqualified_dependencies":)"
              << std::ranges::count_if(m.dependencies, [&](const auto& dep) {
                    return !plan.stateless_dependencies.contains(dep);
                 }) << "}\n";
    return std::cout ? 0 : 1;
}
}
