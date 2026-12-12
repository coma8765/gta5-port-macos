#include "loader/internal.hpp"

#include <algorithm>
#include <set>

namespace ps5::loader {
std::vector<Provider> guest_exports(const Mapping&);

namespace {
bool writable(const Module& m, uint64_t target) {
    return std::any_of(m.segments.begin(), m.segments.end(), [&](Segment s) {
        return (s.flags & 2) && s.memsz >= 8 && target >= s.vaddr &&
               target - s.vaddr <= s.memsz - 8;
    });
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
};
using Scope = std::map<std::string, std::vector<Offer>>;

Scope scope(const Plan& plan, const LinkOptions& options) {
    Scope result;
    for (const auto& image : plan.modules) {
        for (auto& provider : guest_exports(image))
            result[provider.identity.identifier].push_back({std::move(provider), &image});
    }
    // Only the mapped ELF graph can supply guest exports. Keep an empty
    // bucket for a forged source so it cannot trigger weak or lazy fallback.
    for (const auto& provider : options.providers) {
        auto& offers = result[provider.identity.identifier];
        if (provider.source == ProviderSource::runtime) offers.push_back({provider, nullptr});
    }
    return result;
}

std::string incompatible(SymbolKind required) {
    return required == SymbolKind::function ? "incompatible_callable" : "incompatible_data";
}

std::string requirements(const Mapping& image, const LinkOptions& options,
                         const Relocation& r, Binding& b) {
    const auto& sym = image.module.symbols[r.symbol];
    auto& id = b.required;
    id.identifier = sym.name;
    id.abi = image.module.abi;
    id.kind = r.type == 7 ? SymbolKind::function : kind(sym);
    if (r.type == 7 && kind(sym) == SymbolKind::data) return "incompatible_callable";

    auto it = options.imports.find({image.name, r.symbol});
    if (it == options.imports.end()) return {};
    const auto& extra = it->second;
    id.module = extra.module;
    id.version = extra.version;
    if (!extra.identifier.empty() && extra.identifier != id.identifier) return "invalid_symbol";
    if (extra.abi && extra.abi != id.abi) return "abi_mismatch";
    if (id.kind == SymbolKind::unknown) id.kind = extra.kind;
    else if (extra.kind != SymbolKind::unknown && extra.kind != id.kind)
        return incompatible(id.kind);
    return {};
}

std::string select(std::span<const Offer> offers, Binding& b) {
    if (offers.empty()) return "invalid_provider_source";
    const auto& need = b.required;
    // Ordinary ELF interposition fixes the first definition before checking
    // its type. Explicit module or version requirements filter the full scope.
    if (offers.front().image && !need.module && !need.version) offers = offers.first(1);
    const Offer* match = nullptr;
    bool module = false, abi = false, version = false;
    for (const auto& offer : offers) {
        const auto& id = offer.provider.identity;
        if (need.module && id.module != need.module) continue;
        module = true;
        if (id.abi != need.abi) continue;
        abi = true;
        if (need.version && id.version != need.version) continue;
        version = true;
        if (need.kind != SymbolKind::unknown && id.kind != need.kind) continue;
        if (match) return "ambiguous_provider";
        match = &offer;
    }
    // Report the furthest satisfied qualifier independently of input order.
    if (!module) return "module_mismatch";
    if (!abi) return "abi_mismatch";
    if (!version) return "version_mismatch";
    if (!match) return incompatible(need.kind);
    b.selected = match->provider;
    b.provider = match->image ? match->image->name : "runtime";
    b.value = b.selected->address;
    b.decision = BindingDecision::bound;
    return {};
}

std::string resolve(const Mapping& image, const LinkOptions& options, const Scope& providers,
                    const Relocation& r, Binding& b) {
    const auto& m = image.module;
    b.addend = r.addend;
    std::string conflict;
    if (r.symbol && r.symbol < m.symbols.size()) {
        b.symbol = m.symbols[r.symbol].name;
        conflict = requirements(image, options, r, b);
    }
    if (r.vaddr > UINT64_MAX - image.bias) return "relocation_target_overflow";
    b.target = image.bias + r.vaddr;
    if (r.type != 1 && r.type != 6 && r.type != 7 && r.type != 8)
        return "unsupported_relocation";
    if (b.target > UINT64_MAX - 7 || !writable(m, r.vaddr)) return "invalid_relocation_target";
    // Stored values use modulo 2^64 arithmetic, independently of write bounds.
    if (r.type == 8) {
        b.provider = image.name;
        b.value = image.bias + uint64_t(r.addend);
        b.decision = BindingDecision::relative;
        return {};
    }
    if (b.symbol.empty()) return "invalid_symbol";
    if (m.versioned) return "unsupported_symbol_version";
    const auto& sym = m.symbols[r.symbol];
    if ((sym.info & 15) > 2 || ((sym.info >> 4) != 1 && (sym.info >> 4) != 2))
        return "unsupported_symbol";
    if (!conflict.empty()) return conflict;
    if (auto it = providers.find(b.symbol); it != providers.end()) {
        if (auto reason = select(it->second, b); !reason.empty()) return reason;
    } else if (!sym.section && (sym.info >> 4) == 2) {
        b.provider = "undefined_weak";
        b.decision = BindingDecision::weak_zero;
    } else {
        b.deferred = r.type == 7 && r.plt && !m.bind_now;
        if (b.deferred) b.decision = BindingDecision::deferred;
        return "unresolved_symbol";
    }
    if (r.type == 1) b.value += uint64_t(r.addend);
    return {};
}
}

void link(Plan& plan, const std::map<std::string, uint64_t>& services) {
    LinkOptions options;
    if (!plan.modules.empty()) {
        for (const auto& [name, address] : services) {
            SymbolIdentity id;
            id.identifier = name;
            id.abi = plan.modules.front().module.abi;
            id.kind = SymbolKind::function;
            options.providers.push_back({std::move(id), ProviderSource::runtime, address});
        }
    }
    link(plan, options);
}

void link(Plan& plan, const LinkOptions& options) {
    const auto providers = scope(plan, options);
    for (const auto& image : plan.modules) {
        // Emit failures in breadth-first module order, then DT_NEEDED and
        // relocation order within each module. Candidate paths are diagnostic
        // if another path satisfied the same dependency.
        std::set<std::string> resolved;
        for (auto& c : image.module.candidates)
            if (c.reason.empty()) resolved.insert(c.dependency);
        for (auto& c : image.module.candidates)
            if (!resolved.contains(c.dependency))
                plan.blockers.push_back(image.name + ":" + c.reason + ":" + c.path);
        std::set<uint64_t> writes;
        for (const auto& r : image.module.relocations) {
            Binding b;
            b.module = image.name;
            b.type = r.type;
            b.reason = resolve(image, options, providers, r, b);
            if (b.reason.empty() || b.deferred) {
                auto next = writes.lower_bound(b.target);
                if ((next != writes.end() && *next - b.target < 8) ||
                    (next != writes.begin() && b.target - *std::prev(next) < 8)) {
                    b.reason = "overlapping_relocations";
                    b.deferred = false;
                    b.decision = BindingDecision::rejected;
                    b.selected.reset();
                    b.provider.clear();
                    b.value = 0;
                } else {
                    writes.insert(next, b.target);
                }
            }
            if (!b.reason.empty() && !b.deferred)
                plan.blockers.push_back(image.name + ":" + b.reason + ":" + std::to_string(r.type)
                                        + ":" + b.symbol);
            plan.bindings.push_back(std::move(b));
        }
    }
}
}
