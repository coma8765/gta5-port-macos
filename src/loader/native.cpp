#include "loader/internal.hpp"
#include "loader/native_image.hpp"

#include <algorithm>

namespace ps5::loader {
namespace {
bool valid_nid(std::string_view name) {
    return name.size() == 11 && name.find_first_not_of(native_alphabet) == name.npos;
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

std::string offer_pair(const Plan& plan, const NativeDependency& dep, const std::string& suffix,
                       std::map<uint64_t, const NativeExport*>& addresses, LinkOptions& out,
                       std::span<const Mapping> resident = {}) {
    std::set<std::string> nids;
    for (const auto& exp : dep.exports) {
        if (!valid_nid(exp.nid)) return "invalid_native_identifier";
        if (!nids.insert(exp.nid).second) return "ambiguous_provider";
        if (exp.kind != SymbolKind::function && exp.kind != SymbolKind::data)
            return "unknown_provider_kind";
        if (exp.convention != native_convention(exp.kind)) return "calling_convention_mismatch";
        // The same catalog export may be requested with different local
        // suffixes. Distinct exports may never claim the same address.
        if (!exp.address || exp.address >= (1ull << 47) ||
            addresses.try_emplace(exp.address, &exp).first->second != &exp)
            return "invalid_provider_address";
        for (const auto images : {std::span<const Mapping>{plan.modules}, resident})
            for (const auto& image : images)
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
    std::map<uint64_t, const NativeExport*> addresses;
    for (const auto& [name, match] : requested) {
        if (auto error = match.error(); !error.empty()) return error;
        const auto& suffix = m.import_hints.at(name).suffix;
        if (!modules.insert(suffix[3]).second || !libraries.insert(suffix[1]).second)
            return "ambiguous_native_tags";
        suffixes.emplace(suffix, match.selected);
        if (auto error = offer_pair(plan, *match.selected, suffix, addresses, out); !error.empty())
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
// Runtime offers own the identities they implement. A bundled image can
// supply additional functions, but cannot share ownership of mutable data
// with the runtime. Keep the importer's IDs local to this decision.
using BundledSymbols = std::map<uint32_t, uint64_t>;

std::string bundled(const Mapping& image, const NativeImports& imports, std::string_view dep,
                    const LinkOptions& options, bool& needed, BundledSymbols* symbols) {
    needed = false;
    if (!options.scoped_native || !dep.ends_with(".prx") || image.name != "sce_module/" + std::string(dep))
        return "unsupported_library_type";
    const auto& m = image.module;
    if (m.elf_type != 0xfe18 || !native_image(m)) return "unsupported_library_type";
    if (!image.native_imports.valid || !m.native_exports || image.native_imports.abi != m.abi)
        return "invalid_native_tags";
    const auto module = std::ranges::find_if(imports.modules, [&](const auto& item) {
        return item.second.dependency == dep;
    });
    if (!imports.valid || module == imports.modules.end()) return "invalid_native_tags";
    const auto& mod = module->second;

    std::map<uint8_t, std::map<std::string_view, SymbolKind>> runtime;
    bool owns_data = false;
    for (const auto& offer : options.native_dependencies) {
        if (offer.dependency != dep || offer.abi != imports.abi) continue;
        // Object backing belongs to the session, even if another importer
        // asks for a different library revision from this same file.
        if (std::ranges::any_of(offer.exports, [](const auto& e) { return e.kind == SymbolKind::data; }))
            owns_data = true;
        if (offer.module != mod.name || offer.module_bits != mod.version) continue;
        if (offer.startup == NativeStartup::unknown) return "unsupported_native_startup";
        if (offer.startup != NativeStartup::stateless && !offer.exports.empty())
            return "invalid_offline_exports";
        const auto lib = std::ranges::find_if(imports.libraries, [&](const auto& item) {
            return item.second.name == offer.library && item.second.version == offer.library_bits;
        });
        if (lib == imports.libraries.end()) continue;
        auto [revision, unique] = runtime.try_emplace(lib->first);
        if (!unique) return "ambiguous_dependency";
        for (const auto& exp : offer.exports)
            if (!revision->second.emplace(exp.nid, exp.kind).second) return "ambiguous_provider";
    }

    std::vector<const NativeImports::Reference*> missing;
    for (const auto& ref : imports.symbols) {
        if (ref.module != module->first) continue;
        if (!valid_nid(ref.nid) || !imports.libraries.contains(ref.library)) return "invalid_native_identifier";
        if (ref.type != 1 && ref.type != 2) return "symbol_kind_mismatch";
        if (auto it = runtime.find(ref.library); it != runtime.end()) {
            const auto match = it->second.find(ref.nid);
            if (match != it->second.end()) {
                if (match->second != (ref.type == 2 ? SymbolKind::function : SymbolKind::data))
                    return "symbol_kind_mismatch";
                continue;
            }
        }
        if (ref.type != 2) return "symbol_kind_mismatch";
        needed = true;
        missing.push_back(&ref);
    }
    if (m.abi != 0x209 || m.abi != imports.abi) return "abi_mismatch";
    if (!m.soname.empty() && m.soname != dep) return "identity_mismatch";
    const auto& tags = *m.native_exports;
    if (tags.module.name != mod.name) return "module_mismatch";
    if (tags.module.version != mod.version) return "version_mismatch";
    if (owns_data && needed) return "runtime_object_conflict";
    for (const auto* ref : missing) {
        const auto& lib = imports.libraries.at(ref->library);
        const auto exported = std::ranges::find_if(tags.libraries, [&](const auto& item) {
            return item.second.name == lib.name;
        });
        if (exported == tags.libraries.end()) return "module_mismatch";
        if (exported->second.version != lib.version) return "version_mismatch";
        const auto key = ref->nid + "#" + native_alphabet.at(exported->first) + "#A";
        const auto address = image.exports.find(key);
        if (address == image.exports.end()) return "unresolved_symbol";
        if (!image.functions.contains(key)) return "symbol_kind_mismatch";
        if (symbols) symbols->emplace(ref->symbol_index, address->second);
    }
    return {};
}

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

std::string match_bundled_library(const Mapping& image, const NativeImports& imports,
                                  std::string_view dep, const LinkOptions& options, bool& needed) {
    return bundled(image, imports, dep, options, needed, nullptr);
}

// Module and library IDs are separate namespaces. The undefined symbol
// selects a pair; descriptor order does not associate a library with a module.
std::string qualify_scoped(const Plan& plan, const Mapping& image, const NativeImports& imports,
                           const LinkOptions& options, ScopedOffers& offers,
                           std::map<uint64_t, const NativeExport*>& addresses, PluginResidents resident) {
    auto& out = offers.runtime;
    auto& stateless = offers.stateless;
    const auto& catalog = options.native_dependencies;
    const auto& m = image.module;
    const bool main = !resident && &image == &plan.modules.front();
    const auto existing = resident.value_or(std::span<const Mapping>{});
    if (!imports.valid || m.elf_type != (main ? 0xfe10 : 0xfe18) ||
        imports.abi != m.abi || imports.modules.size() != m.dependencies.size())
        return "invalid_native_tags";
    std::set<std::string_view> observed;
    std::map<std::string_view, const Mapping*> guests;
    BundledSymbols functions;
    auto problem = [&](std::string_view dep, std::string reason) {
        if (image.name.starts_with("sce_module/") || resident) reason += ":" + std::string(dep);
        return reason;
    };
    for (const auto& c : m.candidates) {
        if (c.reason == "module_read_limit" || placement_error(c)) return problem(c.dependency, c.reason);
        if (c.reason == "missing_dependency") continue;
        if (c.reason.empty()) {
            const Mapping* child = nullptr;
            for (const auto images : {std::span<const Mapping>{plan.modules}, existing})
                for (const auto& item : images) {
                    if (item.name != c.path) continue;
                    if (child) return problem(c.dependency, "ambiguous_dependency");
                    child = &item;
                }
            if (!child || child->module.elf_type != 0xfe18 || !observed.insert(c.dependency).second)
                return problem(c.dependency, "ambiguous_dependency");
            if (child == &image) return problem(c.dependency, "dependency_cycle");
            bool needed;
            const auto error = c.path.starts_with("sce_module/")
                ? bundled(*child, imports, c.dependency, options, needed, &functions)
                : match_application_library(*child, imports, c.dependency, options);
            if (!error.empty()) return problem(c.dependency, error);
            guests.emplace(c.dependency, child);
            continue;
        }
        // A non-ELF, non-SELF .sprx alias in fakelib cannot supply any
        // guest exports. Keep it visible to offline and duplicate checks.
        // Only a matching stateless provider can satisfy the dependency.
        if (c.reason == "unsupported_wrapper" && c.dependency.ends_with(".prx") &&
            c.path == "fakelib/" + c.dependency.substr(0, c.dependency.size() - 4) + ".sprx" &&
            observed.insert(c.dependency).second) continue;
        if (c.reason != "unsupported_library_type" || c.elf_type != 0xfe18 ||
            c.path != "sce_module/" + c.dependency || !observed.insert(c.dependency).second)
            return problem(c.dependency, "ambiguous_dependency");
        if (c.abi != m.abi) return problem(c.dependency, "abi_mismatch");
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
        auto& id = out.imports[{image.name, ref.symbol_index}];
        id = {mod.dependency, m.abi, version(mod.version, lib.version), SymbolKind::unknown, name};
        auto mapped = guests.find(mod.dependency);
        if (auto it = functions.find(ref.symbol_index); it != functions.end()) {
            if (mapped == guests.end() || ref.type != 2 ||
                name != ref.nid + "#" + native_alphabet.at(ref.library) + "#" + native_alphabet.at(ref.module))
                return "invalid_native_tags";
            Provider provider{id, ProviderSource::guest, it->second};
            provider.identity.kind = SymbolKind::function;
            offers.guest.try_emplace(name, mapped->second, std::move(provider));
            continue;
        }
        if (mapped == guests.end() || mapped->second->name.starts_with("sce_module/")) {
            requested.try_emplace(Pair{mod.dependency, lib.name}, Request{&ref});
            continue;
        }
        // match_application_library checked the exact pair, revision and kind.
        // Only translate the suffix for a validated addressable definition.
        const auto& child = *mapped->second;
        const auto& libs = child.module.native_exports->libraries;
        auto exported = std::ranges::find_if(libs, [&](const auto& item) {
            return item.second.name == lib.name;
        });
        if (exported == libs.end()) return "module_mismatch";
        const auto symbol = ref.nid + "#" + native_alphabet.at(exported->first) + "#A";
        auto address = child.exports.find(symbol);
        if (address == child.exports.end()) return "unresolved_symbol";
        auto provided = child.functions.contains(symbol) ? SymbolKind::function : SymbolKind::data;
        if (provided != (ref.type == 2 ? SymbolKind::function : SymbolKind::data))
            return "symbol_kind_mismatch";
        Provider provider{id, ProviderSource::guest, address->second};
        provider.identity.kind = provided;
        offers.guest.try_emplace(name, &child, std::move(provider));
    }

    // Select an exact revision before offering any symbols. Offline proofs
    // still require a unique declaration across the entire catalog.
    for (const auto& dep : catalog) {
        // A selected image supersedes an empty no-load declaration. It
        // never turns a mapped dependency into a stateless replacement.
        if (guests.contains(dep.dependency) && !requested.contains({dep.dependency, dep.library})) {
            if (dep.startup == NativeStartup::offline_lazy || dep.startup == NativeStartup::offline_unused) {
                if (!dep.exports.empty()) return problem(dep.dependency, "invalid_offline_exports");
                if (std::ranges::count(catalog, dep.dependency, &NativeDependency::dependency) != 1)
                    return problem(dep.dependency, "ambiguous_dependency");
            }
            continue;
        }
        if (dep.allow_unused && !requested.contains({dep.dependency, dep.library}) &&
            (dep.startup == NativeStartup::stateless || dep.startup == NativeStartup::offline_lazy)) {
            // Both IDs must be unused. A reference that pairs either ID
            // with a different partner still fails qualify_offline.
            NativeDependency declaration{dep.dependency, dep.module, dep.library, dep.module_bits,
                                         dep.library_bits, dep.abi, NativeStartup::offline_unused, {}};
            if (auto error = qualify_offline(declaration, imports, catalog, observed, stateless); !error.empty())
                return problem(dep.dependency, error);
            continue;
        }
        if (dep.startup == NativeStartup::offline_lazy || dep.startup == NativeStartup::offline_unused) {
            if (auto error = qualify_offline(dep, imports, catalog, observed, stateless); !error.empty())
                return problem(dep.dependency, error);
            continue;
        }
        const Pair pair{dep.dependency, dep.library};
        auto it = requested.find(pair);
        if (it == requested.end()) continue;
        auto& request = it->second;
        const auto& mod = imports.modules.at(request.ref->module);
        const auto& lib = imports.libraries.at(request.ref->library);
        if (!request.match.consider(dep, mod.name, lib.name, mod.version, lib.version, m.abi))
            return problem(dep.dependency, "ambiguous_dependency");
    }

    for (const auto& [pair, request] : requested) {
        if (!request.match.offered) continue; // Preserve eager and lazy missing-import policy.
        if (auto error = request.match.error(); !error.empty()) return problem(pair.first, error);
        const auto& dep = *request.match.selected;
        const auto suffix = m.symbols.at(request.ref->symbol_index).name.substr(11);
        if (auto error = offer_pair(plan, dep, suffix, addresses, out, existing); !error.empty())
            return problem(dep.dependency, error);
        if (!guests.contains(dep.dependency)) stateless.insert(dep.dependency);
    }
    if (image.name.starts_with("sce_module/"))
        for (const auto& dep : m.dependencies)
            if (!guests.contains(dep) && !stateless.contains(dep))
                return problem("sce_module/" + dep, "missing_dependency");
    return {};
}
}
