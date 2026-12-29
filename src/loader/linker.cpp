#include "loader/internal.hpp"

#include <algorithm>
#include <set>
#include <stdexcept>

namespace ps5::loader {

namespace {
bool writable(const Module& m, uint64_t target) {
    return std::any_of(m.segments.begin(), m.segments.end(), [&](Segment s) {
        return (s.flags & 2) && s.memsz >= 8 && target >= s.vaddr &&
               target - s.vaddr <= s.memsz - 8;
    });
}

std::string write_target(const Mapping& image, const Relocation& r, uint64_t& target) {
    if (r.vaddr > UINT64_MAX - image.bias) return "relocation_target_overflow";
    target = image.bias + r.vaddr;
    const auto& m = image.module;
    if (r.type == 16) { // R_X86_64_DTPMOD64, local module only
        if ((m.elf_type != 0xfe10 && m.elf_type != 0xfe18) || m.abi != 0x209 ||
            !m.tls || !m.tls->memsz || r.plt || r.symbol || r.addend)
            return "unsupported_relocation";
    } else if (r.type != 1 && r.type != 6 && r.type != 7 && r.type != 8)
        return "unsupported_relocation";
    if (target > UINT64_MAX - 7 || !writable(image.module, r.vaddr)) return "invalid_relocation_target";
    return {};
}

bool claim_write(const Module& m, std::set<uint64_t>& writes, uint64_t offset) {
    // Compact offsets are already sorted and disjoint. Compare in
    // module coordinates so we need no second, biased copy of the table.
    if (m.compact_relative) {
        auto next = std::ranges::lower_bound(m.relative, offset, {}, &Relative::vaddr);
        if ((next != m.relative.end() && next->vaddr - offset < 8) ||
            (next != m.relative.begin() && offset - std::prev(next)->vaddr < 8)) return false;
    }
    auto next = writes.lower_bound(offset);
    if ((next != writes.end() && *next - offset < 8) ||
        (next != writes.begin() && offset - *std::prev(next) < 8)) return false;
    writes.insert(next, offset);
    return true;
}

SymbolKind kind(const Symbol& symbol) {
    switch (symbol.info & 15) {
    case 1: return SymbolKind::data;
    case 2: return SymbolKind::function;
    default: return SymbolKind::unknown;
    }
}

struct Offer {
    Provider provider;
    const Mapping* image;
    bool valid_address{true};
};
using Offers = std::map<std::string, std::vector<Offer>>;
struct Scope {
    Offers shared;
    std::map<const Mapping*, Offers> local;
};
struct Descriptors {
    const LinkOptions& shared;
    const std::map<const Mapping*, ScopedOffers>& local;
};

Scope scope(const Plan& plan, const Descriptors& descriptors) {
    Scope result;
    for (const auto& image : plan.modules) {
        auto& offers = descriptors.local.empty() ? result.shared : result.local[&image];
        for (auto& provider : guest_exports(image))
            offers[provider.identity.identifier].push_back({std::move(provider), &image});
    }
    // Only the mapped ELF graph can supply guest exports. Keep an empty
    // bucket for a forged source so it cannot trigger weak or lazy fallback.
    auto runtime = [&](Offers& table, const LinkOptions& options) {
        for (const auto& provider : options.providers) {
            auto& offers = table[provider.identity.identifier];
            if (provider.source == ProviderSource::runtime)
                offers.push_back({provider, nullptr, valid_runtime_address(plan, provider)});
        }
    };
    runtime(result.shared, descriptors.shared);
    for (const auto& [image, local] : descriptors.local) {
        auto& table = result.local.at(image);
        runtime(table, local.runtime);
        for (const auto& [name, guest] : local.guest)
            table[name].push_back({guest.second, guest.first});
    }
    return result;
}

std::string incompatible(SymbolKind required) {
    return required == SymbolKind::function ? "incompatible_callable" : "incompatible_data";
}

struct Import {
    const Symbol* symbol{};
    bool called{}, got{};
    const SymbolIdentity* qualifiers{};
};

using Imports = std::map<std::pair<std::string, uint32_t>, Import>;

// Collect uses before resolving any write. A later JUMP_SLOT establishes
// callability for GOT and absolute references to the same ELF symbol too.
Imports collect_imports(const Plan& plan) {
    Imports imports;
    for (const auto& image : plan.modules) {
        const auto& symbols = image.module.symbols;
        for (const auto& r : image.module.relocations) {
            if (r.type == 8 || !r.symbol || r.symbol >= symbols.size()) continue;
            auto& use = imports[{image.name, r.symbol}];
            use.symbol = &symbols[r.symbol];
            if (r.type == 6) use.got = true;
            if (r.type == 7) use.called = true;
        }
    }
    return imports;
}

bool qualify(Imports& imports, const LinkOptions& options) {
    for (const auto& [key, id] : options.imports) {
        auto it = imports.find(key);
        if (it == imports.end() || it->second.symbol->section || id.identifier.empty() ||
            id.identifier != it->second.symbol->name)
            return false;
        it->second.qualifiers = &id;
    }
    return true;
}

std::string requirements(const Mapping& image, const Import& use,
                         const Relocation& r, Binding& b) {
    const auto& sym = image.module.symbols[r.symbol];
    auto& id = b.required;
    id.identifier = sym.name;
    id.abi = image.module.abi;
    id.kind = use.called ? SymbolKind::function : kind(sym);
    if (use.called) b.kind_evidence = "JUMP_SLOT";
    else if (id.kind != SymbolKind::unknown) b.kind_evidence = "st_info";
    if (use.called && kind(sym) == SymbolKind::data) return "incompatible_callable";

    if (!use.qualifiers) return {};
    const auto& extra = *use.qualifiers;
    id.module = extra.module;
    id.version = extra.version;
    if (extra.abi && extra.abi != id.abi) return "abi_mismatch";
    if (id.kind == SymbolKind::unknown) {
        id.kind = extra.kind;
        if (id.kind != SymbolKind::unknown) b.kind_evidence = "import_descriptor";
    } else if (extra.kind != SymbolKind::unknown && extra.kind != id.kind)
        return incompatible(id.kind);
    return {};
}

std::string select(std::span<const Offer> offers, const Import& use, bool native_import, Binding& b) {
    if (offers.empty()) return "invalid_provider_source";
    const auto& need = b.required;
    // Ordinary ELF interposition fixes the first definition before checking
    // its type. Explicit module or version requirements filter the full scope.
    if (!native_import && offers.front().image && !need.module && !need.version)
        offers = offers.first(1);
    const Offer* match = nullptr;
    bool module = false, abi = false, version = false;
    bool unknown_kind = false, invalid_address = false;
    for (const auto& offer : offers) {
        const auto& id = offer.provider.identity;
        if (need.module && id.module != need.module) continue;
        module = true;
        if (id.abi != need.abi) continue;
        abi = true;
        if (need.version && id.version != need.version) continue;
        version = true;
        if (!offer.image && id.kind == SymbolKind::unknown) {
            unknown_kind = true;
            continue;
        }
        if (need.kind != SymbolKind::unknown && id.kind != need.kind) continue;
        if (!offer.valid_address) {
            invalid_address = true;
            continue;
        }
        if (match) return "ambiguous_provider";
        match = &offer;
    }
    // Report the furthest satisfied qualifier independently of input order.
    if (!module) return "module_mismatch";
    if (!abi) return "abi_mismatch";
    if (!version) return "version_mismatch";
    const bool untyped_got = use.got && need.kind == SymbolKind::unknown;
    if (!match) {
        if (invalid_address) return "invalid_provider_address";
        if (unknown_kind && need.kind != SymbolKind::function) return "unknown_provider_kind";
        return untyped_got ? "incompatible_callable" : incompatible(need.kind);
    }
    // Data competes in untyped lookup, but cannot alone satisfy a potentially called slot.
    if (untyped_got && !match->image && match->provider.identity.kind == SymbolKind::data)
        return "incompatible_callable";
    // A native candidate must pass every known constraint before a lazy call
    // may defer. The candidate itself cannot supply missing import evidence.
    if (native_import && (!need.module || need.module->empty() || !need.version ||
                          need.version->empty() || need.kind == SymbolKind::unknown))
        return "insufficient_import_evidence";
    b.selected = match->provider;
    b.provider = match->image ? match->image->name : "runtime";
    b.value = b.selected->address;
    b.decision = BindingDecision::bound;
    return {};
}

std::string resolve(const Mapping& image, size_t index, const Imports& imports, const Scope* providers,
                    const LegacyServices& services, const Relocation& r, Binding& b) {
    const auto& m = image.module;
    b.offset = r.vaddr;
    b.addend = r.addend;
    std::string conflict;
    const Import* use = nullptr;
    bool native = false;
    if (r.type != 8 && r.symbol && r.symbol < m.symbols.size()) {
        const auto& sym = m.symbols[r.symbol];
        b.symbol = sym.name;
        use = &imports.at({image.name, r.symbol});
        native = !sym.section && (m.elf_type == 0xfe10 || m.elf_type == 0xfe18 || m.module_kind == "self");
        if (native && (sym.visibility & 3)) conflict = "unsupported_import_visibility";
        else conflict = requirements(image, *use, r, b);
    }
    if (auto error = write_target(image, r, b.target); !error.empty()) return error;
    // Stored values use modulo 2^64 arithmetic, independently of write bounds.
    if (r.type == 8) {
        b.provider = image.name;
        b.value = Relative{r.vaddr, r.addend}.value(image.bias);
        b.decision = BindingDecision::relative;
        return {};
    }
    if (!providers) return "invalid_import_metadata";
    if (r.type == 16) {
        if (m.elf_type != (index ? 0xfe18 : 0xfe10)) return "unsupported_relocation";
        b.provider = image.name;
        b.value = Plan::tls_module_id(index);
        b.decision = BindingDecision::tls_module;
        return {};
    }
    if (!use || b.symbol.empty()) return "invalid_symbol";
    if (m.versioned) return "unsupported_symbol_version";
    const auto& sym = m.symbols[r.symbol];
    // STV_INTERNAL and STV_HIDDEN definitions cannot use another image's export.
    const auto visibility = sym.visibility & 3;
    if (sym.section && (visibility == 1 || visibility == 2)) return "unsupported_local_definition";
    if ((sym.info & 15) > 2 || ((sym.info >> 4) != 1 && (sym.info >> 4) != 2))
        return "unsupported_symbol";
    const auto& table = providers->local.empty() ? providers->shared : providers->local.at(&image);
    const auto offers = table.find(b.symbol);
    // Guest exports precede runtime offers. A definition without a guest
    // match cannot be supplied by a service or deferred to lazy lookup.
    if (sym.section && (offers == table.end() || offers->second.empty() ||
                        !offers->second.front().image))
        return "unresolved_symbol";
    if (offers == table.end() && services.contains(b.symbol))
        return "legacy_provider_untyped";
    if (!conflict.empty()) return conflict;
    auto unresolved = [&](std::string reason) {
        if (r.type == 7 && r.plt && !m.bind_now) {
            b.deferred = true;
            b.decision = BindingDecision::deferred;
        }
        return reason;
    };
    if (offers != table.end()) {
        std::span<const Offer> candidates = offers->second;
        // STV_PROTECTED binds locally only for references in the defining image.
        if (sym.section && visibility == 3) {
            auto own = std::find_if(candidates.begin(), candidates.end(),
                                    [&](const Offer& offer) { return offer.image == &image; });
            if (own == candidates.end()) return "unresolved_symbol";
            candidates = {own, 1};
        }
        auto reason = select(candidates, *use, native, b);
        if (reason == "insufficient_import_evidence") return unresolved(reason);
        if (!reason.empty()) return reason;
    } else if (!native && !sym.section && (sym.info >> 4) == 2) {
        // Undefined weak zero is an ordinary ELF convention. A native
        // provider must still supply every eager write.
        b.provider = "undefined_weak";
        b.decision = BindingDecision::weak_zero;
    } else {
        return unresolved("unresolved_symbol");
    }
    if (r.type == 1) b.value += uint64_t(r.addend);
    return {};
}
}

void validate_writes(const Mapping& image) {
    // Compact relatives passed full writable-span and disjointness checks at parse.
    std::set<uint64_t> writes;
    for (const auto& r : image.module.relocations) {
        uint64_t target;
        if (auto error = write_target(image, r, target); !error.empty())
            throw std::runtime_error(error);
        if (!claim_write(image.module, writes, r.vaddr))
            throw std::runtime_error("overlapping_relocations");
    }
}

void link(Plan& plan, const LinkOptions& options, const LegacyServices& services,
          const NativeImports& scoped, PluginResidents resident) {
    auto imports = collect_imports(plan);
    LinkOptions native;
    const bool profile = options.scoped_native || options.select_requested_dependencies ||
                         !options.native_dependencies.empty();
    std::map<const Mapping*, ScopedOffers> qualified;
    std::vector<NativeDependency> selected;
    const auto* dependencies = &options.native_dependencies;
    std::string error;
    if (profile) {
        if (!options.imports.empty() || !options.providers.empty())
            error = "mixed_native_providers";
        else if (options.scoped_native) {
            std::map<uint64_t, const NativeExport*> addresses;
            // Check selected support libraries before their importers. An
            // unrelated root import must not hide a failing transitive edge.
            const bool ordered = std::ranges::any_of(plan.bundled, &BundledProvider::selected);
            for (size_t i = 0; i < plan.modules.size(); ++i) {
                auto it = plan.modules.begin() + i;
                if (ordered) it = std::ranges::find(plan.modules, plan.initialization.at(i), &Mapping::name);
                if (it == plan.modules.end()) {
                    error = "incomplete_initialization";
                    break;
                }
                const auto& image = *it;
                const auto& tags = &image == &plan.modules.front() ? scoped : image.native_imports;
                auto& local = qualified[&image];
                error = qualify_scoped(plan, image, tags, options, local, addresses, resident);
                if (error.empty() && !qualify(imports, local.runtime)) error = "invalid_import_metadata";
                if (!error.empty()) {
                    if (image.name.starts_with("sce_module/")) error = image.name + ":" + error;
                    break;
                }
            }
        } else {
            if (options.select_requested_dependencies && plan.modules.size() == 1) {
                const auto& names = plan.modules.front().module.dependencies;
                const std::set<std::string_view> requested(names.begin(), names.end());
                for (const auto& candidate : options.native_dependencies)
                    if (requested.contains(candidate.dependency)) selected.push_back(candidate);
                dependencies = &selected;
            }
            error = qualify_native(plan, *dependencies, native);
        }
    }
    const Descriptors descriptors{profile ? native : options, qualified};
    if (error.empty() && !qualify(imports, descriptors.shared)) error = "invalid_import_metadata";
    const bool valid = error.empty();
    if (!valid) plan.blockers.push_back(error);
    else if (options.scoped_native) {
        // The plan-wide set may only certify a replacement if every importer
        // of that dependency independently qualified it.
        for (const auto& [image, local] : qualified)
            plan.stateless_dependencies.insert(local.stateless.begin(), local.stateless.end());
        for (const auto& [image, local] : qualified)
            for (const auto& dep : image->module.dependencies)
                if (!local.stateless.contains(dep)) plan.stateless_dependencies.erase(dep);
    } else {
        for (const auto& dep : *dependencies)
            plan.stateless_dependencies.insert(dep.dependency);
    }
    const auto providers = valid ? scope(plan, descriptors) : Scope{};
    for (size_t index = 0; index < plan.modules.size(); ++index) {
        const auto& image = plan.modules[index];
        // Emit failures in breadth-first module order, then DT_NEEDED and
        // relocation order within each module. Candidate paths are diagnostic
        // if another path satisfied the same dependency.
        std::set<std::string> resolved;
        for (auto& c : image.module.candidates)
            if (c.reason.empty()) resolved.insert(c.dependency);
        for (auto& c : image.module.candidates)
            if (!resolved.contains(c.dependency) && !plan.stateless_dependencies.contains(c.dependency))
                plan.blockers.push_back(image.name + ":" + c.reason + ":" + c.path);
        std::set<uint64_t> writes;
        for (const auto& r : image.module.relocations) {
            Binding b;
            b.module = image.name;
            b.type = r.type;
            b.symbol_index = r.symbol;
            b.reason = resolve(image, index, imports, valid ? &providers : nullptr, services, r, b);
            if ((b.reason.empty() || b.deferred) && !claim_write(image.module, writes, r.vaddr)) {
                b.reason = "overlapping_relocations";
                b.deferred = false;
                b.decision = BindingDecision::rejected;
                b.selected.reset();
                b.provider.clear();
                b.value = 0;
            }
            if (!b.reason.empty() && !b.deferred) {
                auto reason = image.name + ":" + b.reason + ":";
                if (image.name.starts_with("sce_module/") && b.required.module)
                    reason += *b.required.module + ":";
                plan.blockers.push_back(reason + std::to_string(r.type) + ":" + b.symbol);
            }
            plan.bindings.push_back(std::move(b));
        }
    }
}
}
