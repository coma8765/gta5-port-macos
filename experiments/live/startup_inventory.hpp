#pragma once

#include "provider_catalog.hpp"
#include "runtime/module_read.hpp"
#include "loader/relocation_inventory.hpp"
#include "runtime/startup.hpp"

#include <iostream>
#include <set>

namespace ps5::runtime::live_profile {
// Only literals cross the public JSON boundary. Plan blockers can contain
// entry names, candidate paths and import identifiers after the reason.
inline std::string_view startup_reason(std::string_view error) {
    static constexpr std::string_view known[]{
        "missing_metadata", "invalid_metadata", "missing_entry", "invalid_entry",
        "module_read_limit", "short_module_read", "not_regular_file", "module_truncated",
        "unsupported_wrapper", "unsupported_elf", "invalid_phdr", "invalid_segment",
        "invalid_rela", "invalid_relative", "overlapping_relocations", "relocation_scan_limit",
        "invalid_native_tags", "invalid_native_plt", "ambiguous_native_tags",
        "missing_native_libc", "native_object_file_limit", "unsupported_native_object_module",
        "missing_native_object_tags", "invalid_native_object_export", "invalid_native_object_segment",
        "missing_native_object_pointer", "invalid_native_object_pointer",
        "module_mismatch", "version_mismatch", "abi_mismatch", "ambiguous_dependency",
        "missing_dependency", "unsupported_native_startup", "ambiguous_provider",
        "invalid_import_metadata", "conflicting_import_kind", "unresolved_symbol",
        "incompatible_data", "incompatible_callable", "insufficient_import_evidence",
        "native_tls_resolver_unverified",
        "unsupported_relocation", "invalid_relocation_target", "unsupported_permissions",
        "metadata_limit", "dependency_limit", "invalid_scoped_image", "incomplete_scoped_plan"
    };
    for (auto code : known) if (error == code) return code;
    return "startup_inventory_unavailable";
}

struct StartupFinding {
    std::string_view stage = "entry", reason;

    void print() const {
        std::cout << R"({"executed":false,"prepared":false,"profile":"scoped","admission":")";
        if (reason.empty()) std::cout << R"(no_static_blocker")";
        else std::cout << R"(blocked","stage":")" << stage << R"(","reason":")" << reason << '"';
    }
};

inline int inspect_startup(const char* source, StartupFinding& finding) {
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
    // Admission always requires the session's libc. If it is unavailable,
    // retain the legacy static inventory only where it needed no extra backing.
    finding.stage = "native_objects";
    std::optional<content::Bytes> libc;
    std::optional<services::NativeObjects> backing;
    try {
        libc = read_planned_module(*tree, path, remaining);
        if (!libc) throw std::runtime_error("missing_native_libc");
        backing.emplace(*libc, object_base);
    } catch (const std::runtime_error& error) {
        if (std::ranges::any_of(imports.symbols, [&](const auto& ref) {
            return ref.type == 1 && imports.modules.at(ref.module).dependency == "libc.prx" &&
                   ref.nid != "P330P3dFF68";
        })) throw;
        finding.reason = startup_reason(error.what());
    }
    if (finding.reason.empty()) finding.stage = "typed_plan";
    const auto* objects = backing ? &*backing : nullptr;
    const auto options = provider_catalog(session_providers(objects));
    auto plan = plan_typed(entry, [&](std::string_view name) -> std::optional<content::Bytes> {
        if (name == entry) return std::move(image);
        if (name == path) return std::move(libc);
        return read_planned_module(*tree, name, remaining);
    }, options);
    auto issues = startup_blockers(plan);
    if (finding.reason.empty() && !issues.empty()) {
        std::string_view first = issues.front();
        if (first.starts_with(entry + ":")) first.remove_prefix(entry.size() + 1);
        finding.reason = startup_reason(first.substr(0, first.find(':')));
    }
    if (plan.modules.size() != 1) throw std::runtime_error("invalid_scoped_image");
    const auto& main = plan.modules.front();
    const auto& m = main.module;
    if (m.elf_type != 0xfe10 || m.relocations.size() != plan.bindings.size())
        throw std::runtime_error("incomplete_scoped_plan");
    std::set<uint32_t> eager, unresolved, data, functions, stops;
    const auto* flag = std::getenv("PS5_IMPORT_REPORT");
    const bool addresses = flag && std::string_view(flag) == "providers";
    const bool report = addresses || (flag && std::string_view(flag) == "1");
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
                          << ' ' << mod.version << ' ' << lib.version;
                if (addresses) std::cerr << ' ' << (b.selected ? b.selected->address : 0);
                std::cerr << '\n';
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
    const auto missing_objects = std::ranges::count_if(imports.symbols, [&](const auto& ref) {
        return ref.type == 1 && ref.eager && unresolved.contains(ref.symbol_index);
    });
    for (auto index : unresolved) {
        data.erase(index);
        functions.erase(index);
        stops.erase(index);
    }
    // Counts describe addresses only. Even a fully matched entry does not
    // establish dependency initialization, callable behavior or guest execution.
    const auto unqualified = std::ranges::count_if(m.dependencies, [&](const auto& dep) {
        return !plan.stateless_dependencies.contains(dep);
    });
    if (finding.reason.empty() && !unresolved.empty()) finding.reason = "unresolved_eager_import";
    if (finding.reason.empty() && unqualified) finding.reason = "unqualified_dependency";
    finding.print();
    std::cout << R"(,"eager":)" << eager.size() << R"(,"unresolved_eager_objects":)" << missing_objects
              << R"(,"data":)" << data.size() << R"(,"functions":)" << functions.size()
              << R"(,"terminal":)" << stops.size() << R"(,"unresolved":)" << unresolved.size()
              << R"(,"eager_slots":)" << bound << R"(,"deferred_slots":)" << deferred
              << R"(,"rejected_slots":)" << rejected << R"(,"startup_issues":)" << issues.size()
              << R"(,"unqualified_dependencies":)" << unqualified << "}\n";
    return std::cout ? 0 : 1;
}

inline int startup_inventory(const char* source) {
    StartupFinding finding;
    try {
        return inspect_startup(source, finding);
    } catch (const std::exception& error) {
        if (finding.reason.empty()) finding.reason = startup_reason(error.what());
        finding.print();
        std::cout << "}\n";
        return 1;
    }
}
}
