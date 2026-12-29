#include "runtime/startup.hpp"
#include "runtime/tls_resolver.hpp"

#include <algorithm>

namespace ps5::runtime {
namespace {
// Keep validation proportional to the compact table without expanding it into
// bindings or an address set. Disjoint mappings make each table local.
const char* compact_blocker(const loader::Plan& plan) {
    constexpr uint64_t limit = 1ull << 47;
    size_t remaining = loader::relocation_scan_limit;
    std::map<uint64_t, uint64_t> ranges;
    for (const auto& image : plan.modules) {
        const auto& m = image.module;
        if (image.bias >= limit) return "address_limit";
        for (const auto& s : m.segments) {
            if (!s.memsz) continue;
            if (s.vaddr >= limit - image.bias || s.memsz > limit - image.bias - s.vaddr)
                return "address_limit";
            const auto start = image.bias + s.vaddr, end = start + s.memsz;
            const auto next = ranges.lower_bound(start);
            if ((next != ranges.end() && next->first < end) ||
                (next != ranges.begin() && std::prev(next)->second > start))
                return "mapping_overlap";
            ranges.emplace_hint(next, start, end);
        }
        if (!m.compact_relative) continue;
        if (m.relative.size() > remaining) return "relocation_scan_limit";
        remaining -= m.relative.size();
        const auto count = m.relocation_counts.find(8);
        if (count == m.relocation_counts.end() || !count->second || count->second != m.relative.size() ||
            std::ranges::any_of(m.relocations, [](const auto& r) { return r.type == 8; }))
            return "invalid_compact_relative";

        auto contains = [&](uint64_t offset, uint64_t size, unsigned flag) {
            return std::ranges::any_of(m.segments, [&](const auto& s) {
                return (s.flags & flag) && size <= s.memsz && offset >= s.vaddr &&
                       offset - s.vaddr <= s.memsz - size;
            });
        };
        if (m.init_array.has_value() != bool(m.init_array_size) || m.init_array_size % 8 ||
            m.init_array_size > 65536 || (m.init_array && !contains(*m.init_array, m.init_array_size, 4)))
            return "invalid_initializer_array";
        uint64_t end = 0;
        for (const auto& r : m.relative) {
            if (!contains(r.vaddr, 8, 2)) return "invalid_relocation_target";
            if (r.vaddr < end) return "overlapping_relocations";
            end = r.vaddr + 8;
            if (m.init_array && end > *m.init_array && r.vaddr < *m.init_array + m.init_array_size &&
                (r.vaddr < *m.init_array || (r.vaddr - *m.init_array) % 8))
                return "invalid_initializer";
        }
        // Include partial overlaps from either side, even across importers.
        for (const auto& b : plan.bindings) {
            if (b.target > limit - 8) return "invalid_relocation_target";
            if (b.target + 8 <= image.bias) continue;
            const auto first = b.target >= image.bias + 7 ? b.target - image.bias - 7 : 0;
            const auto it = std::ranges::lower_bound(m.relative, first, {}, &loader::Relative::vaddr);
            if (it != m.relative.end() && image.bias + it->vaddr < b.target + 8)
                return "overlapping_relocations";
        }
    }
    return nullptr;
}

// The two suffix IDs are local to the importer. In particular, libScePosix
// and libkernel can share a dependency and version but not this export.
bool resolver_binding(const loader::Mapping& image, const loader::Relocation& r,
                      const loader::Binding& b, uint64_t trap) {
    using namespace loader;
    const auto& tags = image.native_imports;
    const auto& m = image.module;
    if (!tags.valid || tags.abi != 0x209 || m.abi != tags.abi ||
        (r.type != 1 && r.type != 6 && r.type != 7) || r.plt != (r.type == 7) ||
        !r.symbol || r.symbol != b.symbol_index || r.symbol >= m.symbols.size() ||
        m.symbols[r.symbol].section || m.symbols[r.symbol].name != b.symbol ||
        b.symbol.size() != 15 || !b.symbol.starts_with(tls_get_addr_nid) || b.symbol[11] != '#' || b.symbol[13] != '#' ||
        r.addend || b.addend || b.deferred || !b.reason.empty() ||
        b.decision != BindingDecision::bound || b.provider != "runtime" || b.value != trap || !b.selected ||
        b.selected->source != ProviderSource::runtime || b.selected->address != trap)
        return false;
    const auto matches = [&](const SymbolIdentity& id) {
        return id.identifier == b.symbol && id.kind == SymbolKind::function &&
               id.module == "libkernel.prx" && id.abi == m.abi && id.version == "257/1";
    };
    const auto ref = std::ranges::lower_bound(tags.symbols, r.symbol, {}, &NativeImports::Reference::symbol_index);
    if (!matches(b.required) || !matches(b.selected->identity) || ref == tags.symbols.end() ||
        ref->symbol_index != r.symbol || ref->type != 2 || ref->nid != tls_get_addr_nid ||
        native_alphabet.find(b.symbol[12]) != ref->library || native_alphabet.find(b.symbol[14]) != ref->module)
        return false;
    const auto mod = tags.modules.find(ref->module), lib = tags.libraries.find(ref->library);
    return mod != tags.modules.end() && mod->second.dependency == "libkernel.prx" &&
           mod->second.name == "libkernel" && mod->second.version == 0x101 &&
           lib != tags.libraries.end() && lib->second.name == "libkernel" && lib->second.version == 1;
}

// Called only after verifying the ordered binding/relocation correspondence.
bool verified_tls(const loader::Plan& plan, uint64_t trap) {
    using namespace loader;
    if (!trap || !plan.stateless_dependencies.contains("libkernel.prx")) return false;
    try {
        native_tls_layout(plan.modules, main_thread_fs);
    } catch (const std::runtime_error&) {
        return false;
    }
    size_t index = 0;
    for (size_t i = 0; i < plan.modules.size(); ++i) {
        const auto& image = plan.modules[i];
        const auto& m = image.module;
        bool needs_resolver = false, bound = false;
        for (const auto& r : m.relocations) {
            const auto& b = plan.bindings[index++];
            if (r.type == 16) {
                if (!m.tls || !m.tls->memsz || m.elf_type != (i ? 0xfe18 : 0xfe10) ||
                    r.plt || r.symbol || r.addend || b.deferred || b.selected || b.symbol_index ||
                    b.provider != image.name || !b.symbol.empty() ||
                    b.addend || b.decision != BindingDecision::tls_module || b.value != Plan::tls_module_id(i))
                    return false;
                needs_resolver = true;
            } else if (b.symbol.starts_with(tls_get_addr_nid) || (b.selected && b.selected->address == trap)) {
                if (!resolver_binding(image, r, b, trap)) return false;
                bound = true;
            } else continue;
            if (r.vaddr > UINT64_MAX - image.bias || b.target != image.bias + r.vaddr ||
                std::ranges::none_of(m.segments, [&](const auto& s) {
                    return s.flags == 6 && s.memsz >= 8 && r.vaddr >= s.vaddr && r.vaddr - s.vaddr <= s.memsz - 8;
                })) return false;
        }
        if (needs_resolver && !bound) return false;
    }
    return true;
}
}

std::vector<std::string> startup_blockers(const loader::Plan& plan, uint64_t tls_resolver) {
    auto blockers = plan.blockers;
    if (plan.modules.empty()) {
        if (blockers.empty()) blockers.emplace_back("missing_entry");
        return blockers;
    }
    const auto& main = plan.modules.front().module;
    if (std::ranges::none_of(main.segments, [&](const auto& s) {
            return (s.flags & 1) && main.entry >= s.vaddr && main.entry - s.vaddr < s.filesz;
        }))
        blockers.emplace_back("invalid_entry");

    if (std::ranges::any_of(plan.modules, [](const auto& image) { return image.module.compact_relative; })) {
        if (auto reason = compact_blocker(plan)) {
            blockers.emplace_back(reason);
            return blockers;
        }
    }

    // Linker bindings follow module and relocation order. Check completeness
    // before using that correspondence to distinguish PLT calls from eager writes.
    bool needs_tls_resolver = false;
    size_t index = 0;
    for (const auto& image : plan.modules) {
        const auto& module = image.module;
        if (std::ranges::any_of(module.segments, [](auto& s) { return (s.flags & 3) == 3; }))
            blockers.push_back(image.name + ":writable_executable");
        for (const auto& r : module.relocations) {
            if (index == plan.bindings.size()) {
                blockers.emplace_back("incomplete_bindings");
                return blockers;
            }
            const auto& b = plan.bindings[index++];
            if (b.module != image.name || b.offset != r.vaddr || b.type != r.type) {
                blockers.emplace_back("binding_mismatch");
                return blockers;
            }
            if ((r.type == 16 && b.decision != loader::BindingDecision::rejected) ||
                (tls_resolver && b.selected && b.selected->address == tls_resolver))
                needs_tls_resolver = true;
            if (b.deferred) {
                if (!r.plt || r.type != 7 || module.bind_now ||
                    b.decision != loader::BindingDecision::deferred || b.symbol.empty())
                    blockers.emplace_back("invalid_deferred_call");
            } else if (plan.blockers.empty() &&
                       (!b.reason.empty() || b.decision == loader::BindingDecision::rejected ||
                        b.decision == loader::BindingDecision::deferred)) {
                blockers.emplace_back("unresolved_startup_write");
            }
        }
    }
    if (index != plan.bindings.size()) blockers.emplace_back("binding_mismatch");
    if (needs_tls_resolver && !verified_tls(plan, tls_resolver))
        blockers.emplace_back("native_tls_resolver_unverified");
    return blockers;
}

std::vector<std::string> private_blockers(const loader::Plan& plan) {
    auto blockers = startup_blockers(plan);
    // Neither an empty dependency list nor a synthetic ABI test qualifies a
    // private entry. These require independent evidence from 5A and 5B.
    if (std::ranges::any_of(plan.bindings, [](auto& b) { return b.deferred; }))
        blockers.emplace_back("deferred_traps_unverified");
    blockers.emplace_back("startup_abi_unverified");
    blockers.emplace_back("tls_unverified");
    blockers.emplace_back("initializers_unverified");
    blockers.emplace_back("backend_unqualified");
    return blockers;
}
}
