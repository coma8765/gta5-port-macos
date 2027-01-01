#pragma once

#include "dynamic_risks.hpp"
#include "provider_catalog.hpp"
#include "runtime/module_read.hpp"
#include "loader/relocation_inventory.hpp"
#include "runtime/startup.hpp"

#include <algorithm>
#include <iostream>
#include <map>
#include <sstream>

namespace ps5::runtime::live_profile {
// Only literals cross the public JSON boundary. Plan blockers can contain
// entry names, candidate paths and import identifiers after the reason.
inline std::string_view startup_reason(std::string_view error) {
    static constexpr std::string_view known[]{
        "source_io", "read_failed", "source_changed",
        "missing_metadata", "invalid_metadata", "missing_entry", "invalid_entry",
        "ambiguous_patch_source", "invalid_patch_source", "patch_title_mismatch",
        "module_read_limit", "short_module_read", "not_regular_file", "module_truncated", "self_header",
        "unsupported_wrapper", "unsupported_elf", "invalid_phdr", "invalid_segment",
        "invalid_rela", "invalid_relative", "overlapping_relocations", "relocation_scan_limit",
        "invalid_native_tags", "invalid_native_plt", "ambiguous_native_tags",
        "missing_native_libc", "native_object_file_limit", "unsupported_native_object_module",
        "missing_native_object_tags", "invalid_native_object_export", "invalid_native_object_segment",
        "missing_native_object_pointer", "invalid_native_object_pointer",
        "module_mismatch", "version_mismatch", "abi_mismatch", "ambiguous_dependency",
        "identity_mismatch", "symbol_kind_mismatch", "runtime_object_conflict", "dependency_cycle",
        "invalid_initializer", "invalid_initializer_array", "duplicate_initializer", "initializer_limit",
        "missing_dependency", "unsupported_native_startup", "ambiguous_provider",
        "invalid_import_metadata", "conflicting_import_kind", "unresolved_symbol",
        "incompatible_data", "incompatible_callable", "insufficient_import_evidence",
        "native_tls_resolver_unverified", "invalid_scoped_tls", "invalid_scoped_tls_template",
        "address_limit", "native_placement_exhausted", "unstable_native_placement",
        "unsupported_scoped_tail", "overlapping_loads", "mapping_overlap",
        "unsupported_relocation", "invalid_relocation_target", "unsupported_permissions",
        "metadata_limit", "dependency_limit", "invalid_scoped_image", "incomplete_scoped_plan"
    };
    for (auto code : known) if (error == code) return code;
    return "startup_inventory_unavailable";
}

// A rejected support image no longer appears in the published module list.
inline std::string_view blocker_code(const loader::Plan& plan, std::string_view message) {
    auto prefix = message.substr(0, message.find(':'));
    if (prefix.size() < message.size() &&
        (std::ranges::find(plan.modules, prefix, &loader::Mapping::name) != plan.modules.end() ||
         std::ranges::find(plan.bundled, prefix, &loader::BundledProvider::path) != plan.bundled.end()))
        message.remove_prefix(prefix.size() + 1);
    return message.substr(0, message.find(':'));
}

struct StartupFinding {
    std::string_view stage = "entry", reason;

    void print() const {
        std::cout << R"({"executed":false,"prepared":false,"profile":"scoped","admission":")";
        if (reason.empty()) std::cout << R"(no_static_blocker")";
        else std::cout << R"(blocked","stage":")" << stage << R"(","reason":")" << reason << '"';
    }
};

enum class InventoryMode { startup, mappings, risks };

inline int inspect_startup(const char* source, StartupFinding& finding, InventoryMode mode) {
    const bool mappings = mode != InventoryMode::startup;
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
    const auto options = session_catalog(objects);
    auto plan = plan_typed(entry, [&](std::string_view name) -> std::optional<content::Bytes> {
        if (name == entry) return std::move(image);
        if (name == path) return std::move(libc);
        return read_planned_module(*tree, name, remaining);
    }, options);
    auto issues = startup_blockers(plan, scoped_tls_trap);
    if (finding.reason.empty() && !issues.empty())
        finding.reason = startup_reason(blocker_code(plan, issues.front()));
    if (plan.modules.empty()) throw std::runtime_error("invalid_scoped_image");
    const auto* flag = std::getenv("PS5_IMPORT_REPORT");
    if (mappings && flag && std::string_view(flag) == "modules") {
        // Opt-in local lookup only. Keep names and control characters out of JSON.
        for (size_t i = 0; i < plan.modules.size(); ++i) {
            std::cerr << "MODULE " << i << ' ';
            for (unsigned char c : plan.modules[i].name)
                std::cerr << (c >= 32 && c < 127 ? static_cast<char>(c) : '?');
            std::cerr << '\n';
        }
    }
    const bool addresses = flag && std::string_view(flag) == "providers";
    const bool report = addresses || (flag && std::string_view(flag) == "1");
    size_t deferred = 0, rejected = 0, bound = 0, unqualified = 0, missing_objects = 0;
    size_t eager = 0, unresolved = 0, data = 0, functions = 0, stops = 0;
    size_t index = 0;
    for (const auto& mapping : plan.modules) {
        const auto& m = mapping.module;
        if (m.elf_type != (&mapping == &plan.modules.front() ? 0xfe10 : 0xfe18))
            throw std::runtime_error("invalid_scoped_image");
        const auto& tags = mapping.native_imports;
        // The same symbol index in another image is a different import. Keep
        // the worst result for repeated writes to one symbol in this image.
        enum class State { data, function, terminal, unresolved };
        std::map<uint32_t, State> symbols;
        for (const auto& r : m.relocations) {
            if (index == plan.bindings.size()) throw std::runtime_error("incomplete_scoped_plan");
            const auto& b = plan.bindings[index++];
            if (b.module != mapping.name || b.offset != r.vaddr || b.type != r.type ||
                b.symbol_index != r.symbol)
                throw std::runtime_error("incomplete_scoped_plan");
            if (b.decision == BindingDecision::rejected) ++rejected;
            if (b.deferred) ++deferred;
            if (!r.symbol || r.symbol >= m.symbols.size() || m.symbols[r.symbol].section) continue;

            const bool runtime = b.selected && b.selected->source == ProviderSource::runtime;
            const bool terminal = runtime && b.selected->identity.kind == SymbolKind::function &&
                (extended_terminal(b.value, &plan) || std::ranges::any_of(scoped_calls, [&](auto call) {
                    return call.terminal && call.pc == b.value;
                }));
            if (report) {
                const auto it = std::ranges::lower_bound(tags.symbols, r.symbol, {},
                                                         &NativeImports::Reference::symbol_index);
                if (it != tags.symbols.end() && it->symbol_index == r.symbol) {
                    const auto& ref = *it;
                    const auto& mod = tags.modules.at(ref.module);
                    const auto& lib = tags.libraries.at(ref.library);
                    std::cerr << "IMPORT " << r.symbol << ' ' << mod.dependency << ' ' << lib.name
                              << ' ' << ref.nid << ' ' << unsigned(ref.type) << ' '
                              << (b.deferred ? "deferred" : terminal ? "terminal" :
                                  b.decision == BindingDecision::bound ? "bound" : "rejected")
                              << ' ' << mod.version << ' ' << lib.version;
                    if (addresses) std::cerr << ' ' << (b.selected ? b.selected->address : 0);
                    std::cerr << '\n';
                }
            }
            if (r.plt && r.type == 7 && !m.bind_now) continue;
            // The linker already checked the mapped guest definition. Only
            // runtime offers need the scoped trap or native-object check.
            if (b.decision != BindingDecision::bound || !b.selected ||
                (runtime && !scoped_value(b, objects))) {
                symbols[r.symbol] = State::unresolved;
                continue;
            }
            ++bound;
            symbols.try_emplace(r.symbol, b.selected->identity.kind == SymbolKind::data ? State::data :
                                terminal ? State::terminal : State::function);
        }
        eager += symbols.size();
        for (const auto& [symbol, state] : symbols) {
            switch (state) {
            case State::data: ++data; break;
            case State::function: ++functions; break;
            case State::terminal: ++stops; break;
            case State::unresolved:
                ++unresolved;
                break;
            }
        }
        for (const auto& ref : tags.symbols) {
            if (!ref.eager || ref.type != 1) continue;
            const auto it = symbols.find(ref.symbol_index);
            if (it != symbols.end() && it->second == State::unresolved) ++missing_objects;
        }
        for (const auto& dep : m.dependencies) {
            if (!plan.stateless_dependencies.contains(dep) &&
                std::ranges::none_of(m.candidates, [&](const auto& c) {
                    return c.dependency == dep && c.reason.empty();
                })) ++unqualified;
        }
    }
    if (index != plan.bindings.size()) throw std::runtime_error("incomplete_scoped_plan");
    // Counts describe addresses only. Even a fully matched entry does not
    // establish dependency initialization, callable behavior or guest execution.
    if (finding.reason.empty() && unresolved) finding.reason = "unresolved_eager_import";
    if (finding.reason.empty() && unqualified) finding.reason = "unqualified_dependency";
    std::ostringstream layout, risks;
    if (mappings) {
        // A TLS resolver stop still leaves a complete placement plan to inspect.
        // Never report a clean layout for an incomplete dependency graph.
        if (!backing || !plan.blockers.empty() || unqualified || unresolved || rejected) {
            layout << "null";
            risks << "null";
        } else {
            if (finding.reason.empty()) finding.stage = "mappings";
            if (mapping_inventory::report(layout, plan) && finding.reason.empty())
                finding.reason = "scoped_mapping_overlap";
            if (mode == InventoryMode::risks) mapping_inventory::dynamic_risks(risks, plan);
        }
    }
    finding.print();
    if (mappings) std::cout << R"(,"mappings":)" << layout.str();
    if (mode == InventoryMode::risks) std::cout << R"(,"dynamic_risks":)" << risks.str();
    std::cout << R"(,"eager":)" << eager << R"(,"unresolved_eager_objects":)" << missing_objects
              << R"(,"data":)" << data << R"(,"functions":)" << functions
              << R"(,"terminal":)" << stops << R"(,"unresolved":)" << unresolved
              << R"(,"eager_slots":)" << bound << R"(,"deferred_slots":)" << deferred
              << R"(,"rejected_slots":)" << rejected << R"(,"startup_issues":)" << issues.size()
              << R"(,"unqualified_dependencies":)" << unqualified << "}\n";
    return std::cout ? 0 : 1;
}

inline int startup_inventory(const char* source, InventoryMode mode = InventoryMode::startup) {
    StartupFinding finding;
    try {
        return inspect_startup(source, finding, mode);
    } catch (const std::exception& error) {
        if (finding.reason.empty()) finding.reason = startup_reason(error.what());
        finding.print();
        if (mode != InventoryMode::startup) std::cout << R"(,"mappings":null)";
        if (mode == InventoryMode::risks) std::cout << R"(,"dynamic_risks":null)";
        std::cout << "}\n";
        return 1;
    }
}
}
