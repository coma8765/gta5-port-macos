#include "loader/internal.hpp"

#include <algorithm>

namespace ps5::loader {
namespace {
bool valid_nid(std::string_view name) {
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    return name.size() == 11 && name.find_first_not_of(alphabet) == name.npos;
}

// Compare exact words. Do not assume a semantic version ordering or
// silently upgrade to a different library revision.
std::string version(uint16_t module, uint16_t library) {
    return std::to_string(module) + "/" + std::to_string(library);
}

// Both tag layouts select the same exact revision. Track the closest
// mismatch for diagnostics without making selection depend on input order.
struct Selection {
    const NativeDependency* selected{};
    bool offered{}, module_match{}, version_match{};

    bool consider(const NativeDependency& dep, std::string_view module, std::string_view library,
                  uint16_t module_bits, uint16_t library_bits, uint16_t abi) {
        offered = true;
        if (dep.module != module || dep.library != library || module.empty() || library.empty()) return true;
        module_match = true;
        if (dep.module_bits != module_bits || dep.library_bits != library_bits) return true;
        version_match = true;
        if (dep.abi != abi) return true;
        if (selected) return false;
        selected = &dep;
        return true;
    }

    std::string error() const {
        if (!module_match) return "module_mismatch";
        if (!version_match) return "version_mismatch";
        if (!selected) return "abi_mismatch";
        if (selected->startup != NativeStartup::stateless) return "unsupported_native_startup";
        return {};
    }
};

std::string offer_pair(const Mapping& image, const NativeDependency& dep, const std::string& suffix,
                       std::set<uint64_t>& addresses, LinkOptions& out) {
    std::set<std::string> nids;
    for (const auto& exp : dep.exports) {
        if (!valid_nid(exp.nid)) return "invalid_native_identifier";
        if (!nids.insert(exp.nid).second) return "ambiguous_provider";
        if (exp.kind != SymbolKind::function && exp.kind != SymbolKind::data)
            return "unknown_provider_kind";
        if (exp.convention != native_convention(exp.kind)) return "calling_convention_mismatch";
        if (!exp.address || exp.address >= (1ull << 47) || !addresses.insert(exp.address).second)
            return "invalid_provider_address";
        for (const auto& s : image.module.segments)
            if (exp.address >= image.bias + s.vaddr && exp.address - image.bias - s.vaddr < s.memsz)
                return "invalid_provider_address";
        SymbolIdentity id{dep.dependency, dep.abi,
                          version(dep.module_bits, dep.library_bits),
                          exp.kind, exp.nid + suffix};
        out.providers.push_back({std::move(id), ProviderSource::runtime, exp.address});
    }
    return {};
}
}

// Only support one module/library pair per DT_NEEDED and the single-letter
// local IDs checked by the parser. The suffix is meaningful only in this ELF.
// The runtime descriptor supplies a bare NID, never an importer-local ID.
std::string qualify_native(const Plan& plan, const std::vector<NativeDependency>& dependencies,
                           LinkOptions& out) {
    if (plan.modules.size() != 1) return "ambiguous_dependency";
    const auto& image = plan.modules.front();
    const auto& m = image.module;
    if (m.elf_type != 0xfe10 || m.import_hints.size() != m.dependencies.size() ||
        m.import_tag_count != 2 * m.dependencies.size())
        return "invalid_native_tags";
    for (const auto& candidate : m.candidates) {
        if (candidate.reason == "ambiguous_dependency") return "ambiguous_dependency";
        // A resource limit cannot establish absence of a competing guest module.
        if (candidate.reason == "module_read_limit") return "module_read_limit";
    }

    std::map<std::string, Selection> requested;
    for (const auto& dep : dependencies) {
        auto it = m.import_hints.find(dep.dependency);
        if (it == m.import_hints.end()) return "unknown_native_dependency";
        const auto& tags = it->second;
        if (!requested[dep.dependency].consider(dep, tags.module, tags.library,
                                                tags.module_bits, tags.library_bits, m.abi))
            return "ambiguous_dependency";
    }
    if (requested.size() != m.dependencies.size()) return "missing_native_dependency";

    std::set<char> modules, libraries;
    std::map<std::string, const NativeDependency*> suffixes;
    std::set<uint64_t> addresses;
    for (const auto& [name, match] : requested) {
        if (auto error = match.error(); !error.empty()) return error;
        const auto& suffix = m.import_hints.at(name).suffix;
        if (!modules.insert(suffix[3]).second || !libraries.insert(suffix[1]).second)
            return "ambiguous_native_tags";
        suffixes.emplace(suffix, match.selected);
        if (auto error = offer_pair(image, *match.selected, suffix, addresses, out); !error.empty())
            return error;
    }

    for (const auto& r : m.relocations) {
        if (r.type == 8 || !r.symbol || r.symbol >= m.symbols.size()) continue;
        const auto& sym = m.symbols[r.symbol];
        if (sym.section) continue;
        if (sym.name.size() != 15 || !valid_nid(std::string_view(sym.name).substr(0, 11)))
            return "invalid_native_identifier";
        auto it = suffixes.find(sym.name.substr(11));
        if (it == suffixes.end()) return "unknown_native_suffix";
        const auto& hint = m.import_hints.at(it->second->dependency);
        // Import requirements come from the ELF. In particular, a provider
        // does not get to choose the kind of an untyped eager import.
        out.imports[{image.name, r.symbol}] = {
            it->second->dependency, m.abi,
            version(hint.module_bits, hint.library_bits),
            SymbolKind::unknown, sym.name};
    }
    return {};
}

namespace {
// No-load policies are for an entire dependency. A second catalog provider,
// another library on the same module, or a guest candidate defeats that proof.
std::string qualify_offline(const NativeDependency& dep, const NativeImports& imports,
                            const std::vector<NativeDependency>& catalog,
                            const std::set<std::string_view>& observed,
                            std::set<std::string>& stateless) {
    auto module = std::ranges::find_if(imports.modules, [&](const auto& item) {
        return item.second.dependency == dep.dependency;
    });
    if (module == imports.modules.end()) return {}; // Unrequested catalog entry.
    if (observed.contains(dep.dependency) || std::ranges::count(catalog, dep.dependency,
            &NativeDependency::dependency) != 1) return "ambiguous_dependency";
    if (!dep.exports.empty()) return "invalid_offline_exports";
    // Without a referenced suffix there is no independent pairing evidence.
    // Require the same exact name in both namespaces and the dependency stem.
    if (dep.startup == NativeStartup::offline_unused &&
        (dep.module != dep.library || dep.dependency != dep.module + ".prx"))
        return "module_mismatch";
    auto library = std::ranges::find_if(imports.libraries, [&](const auto& item) {
        return item.second.name == dep.library;
    });
    if (dep.module != module->second.name || library == imports.libraries.end())
        return "module_mismatch";
    if (dep.module_bits != module->second.version || dep.library_bits != library->second.version)
        return "version_mismatch";
    if (dep.abi != imports.abi) return "abi_mismatch";

    bool referenced = false;
    for (const auto& ref : imports.symbols) {
        if (ref.module != module->first && ref.library != library->first) continue;
        if (ref.module != module->first || ref.library != library->first)
            return "module_mismatch";
        if (ref.eager || ref.type != 2) return "unsupported_native_startup";
        referenced = true;
    }
    if (referenced != (dep.startup == NativeStartup::offline_lazy))
        return "unsupported_native_startup";
    stateless.insert(dep.dependency);
    return {};
}
}

// Module and library IDs are separate namespaces. The undefined symbol
// selects a pair; descriptor order does not associate a library with a module.
std::string qualify_scoped(const Plan& plan, const NativeImports& imports,
                           const std::vector<NativeDependency>& catalog, LinkOptions& out,
                           std::set<std::string>& stateless) {
    if (plan.modules.size() != 1) return "ambiguous_dependency";
    const auto& image = plan.modules.front();
    const auto& m = image.module;
    if (!imports.valid || m.elf_type != 0xfe10 || imports.abi != m.abi ||
        imports.modules.size() != m.dependencies.size()) return "invalid_native_tags";
    // A nested native image is inventory only. It cannot contribute
    // exports or satisfy the dependency without a matching catalog pair.
    std::set<std::string_view> observed;
    for (const auto& c : m.candidates) {
        if (c.reason == "module_read_limit") return c.reason;
        if (c.reason == "missing_dependency") continue;
        // A non-ELF, non-SELF .sprx alias in fakelib cannot supply any
        // guest exports. Keep it visible to offline and duplicate checks.
        // Only a matching stateless provider can satisfy the dependency.
        if (c.reason == "unsupported_wrapper" && c.dependency.ends_with(".prx") &&
            c.path == "fakelib/" + c.dependency.substr(0, c.dependency.size() - 4) + ".sprx" &&
            observed.insert(c.dependency).second) continue;
        if (c.reason != "unsupported_library_type" || c.elf_type != 0xfe18 ||
            c.path != "sce_module/" + c.dependency || !observed.insert(c.dependency).second)
            return "ambiguous_dependency";
        if (c.abi != m.abi) return "abi_mismatch";
    }
    for (const auto& r : m.relocations)
        if ((r.plt && r.type != 7) || (r.type == 7 && (!r.plt || r.addend)))
            return "invalid_native_plt";

    std::set<std::string_view> modules, libraries;
    for (const auto& [id, tag] : imports.modules)
        if (!modules.insert(tag.name).second) return "ambiguous_native_tags";
    for (const auto& [id, tag] : imports.libraries)
        if (!libraries.insert(tag.name).second) return "ambiguous_native_tags";

    using Pair = std::pair<std::string_view, std::string_view>;
    struct Request {
        const NativeImports::Reference* ref;
        Selection match{};
    };
    std::map<Pair, Request> requested;
    std::map<std::string_view, uint8_t> kinds;
    for (const auto& ref : imports.symbols) {
        const auto& mod = imports.modules.at(ref.module);
        const auto& lib = imports.libraries.at(ref.library);
        const auto& name = m.symbols.at(ref.symbol_index).name;
        if (image.exports.contains(name)) return "ambiguous_provider";
        auto& kind = kinds[name];
        if (kind && ref.type && kind != ref.type) return "conflicting_import_kind";
        if (ref.type) kind = ref.type;
        requested.try_emplace(Pair{mod.dependency, lib.name}, Request{&ref});
        out.imports[{image.name, ref.symbol_index}] = {
            mod.dependency, m.abi, version(mod.version, lib.version), SymbolKind::unknown, name};
    }

    // Select an exact revision before offering any symbols. Offline proofs
    // still require a unique declaration across the entire catalog.
    for (const auto& dep : catalog) {
        if (dep.allow_unused && !requested.contains({dep.dependency, dep.library}) &&
            (dep.startup == NativeStartup::stateless || dep.startup == NativeStartup::offline_lazy)) {
            // Both IDs must be unused. A reference that pairs either ID
            // with a different partner still fails qualify_offline.
            NativeDependency declaration{dep.dependency, dep.module, dep.library, dep.module_bits,
                                         dep.library_bits, dep.abi, NativeStartup::offline_unused, {}};
            if (auto error = qualify_offline(declaration, imports, catalog, observed, stateless); !error.empty())
                return error;
            continue;
        }
        if (dep.startup == NativeStartup::offline_lazy || dep.startup == NativeStartup::offline_unused) {
            if (auto error = qualify_offline(dep, imports, catalog, observed, stateless); !error.empty())
                return error;
            continue;
        }
        const Pair pair{dep.dependency, dep.library};
        auto it = requested.find(pair);
        if (it == requested.end()) continue;
        auto& request = it->second;
        const auto& mod = imports.modules.at(request.ref->module);
        const auto& lib = imports.libraries.at(request.ref->library);
        if (!request.match.consider(dep, mod.name, lib.name, mod.version, lib.version, m.abi))
            return "ambiguous_dependency";
    }

    std::set<uint64_t> addresses;
    for (const auto& [pair, request] : requested) {
        if (!request.match.offered) continue; // Preserve eager and lazy missing-import policy.
        if (auto error = request.match.error(); !error.empty()) return error;
        const auto& dep = *request.match.selected;
        const auto suffix = m.symbols.at(request.ref->symbol_index).name.substr(11);
        if (auto error = offer_pair(image, dep, suffix, addresses, out); !error.empty())
            return error;
        stateless.insert(dep.dependency);
    }
    return {};
}
}
