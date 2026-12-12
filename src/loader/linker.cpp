#include "loader/internal.hpp"

#include <algorithm>
#include <set>

namespace ps5::loader {
namespace {
bool writable(const Module& m, uint64_t target) {
    return std::any_of(m.segments.begin(), m.segments.end(), [&](Segment s) {
        return (s.flags & 2) && s.memsz >= 8 && target >= s.vaddr &&
               target - s.vaddr <= s.memsz - 8;
    });
}

bool add(uint64_t base, int64_t delta, uint64_t& value) {
    if (delta < 0 && uint64_t(0) - uint64_t(delta) > base) return false;
    if (delta > 0 && uint64_t(delta) > UINT64_MAX - base) return false;
    value = base + uint64_t(delta);
    return true;
}

using Services = std::map<std::string, uint64_t>;

std::string resolve(const Plan& plan, const Mapping& image, const Services& services,
                    const Relocation& r, Binding& b) {
    const auto& m = image.module;
    if (r.symbol && r.symbol < m.symbols.size()) b.symbol = m.symbols[r.symbol].name;
    if (r.vaddr > UINT64_MAX - image.bias) return "relocation_target_overflow";
    b.target = image.bias + r.vaddr;
    if (r.type != 1 && r.type != 6 && r.type != 7 && r.type != 8)
        return "unsupported_relocation";
    if (!writable(m, r.vaddr)) return "invalid_relocation_target";
    if (r.type == 8) { // R_X86_64_RELATIVE
        b.provider = image.name;
        if (!add(image.bias, r.addend, b.value)) return "relocation_overflow";
        return {};
    }
    if (r.symbol >= m.symbols.size() || b.symbol.empty()) return "invalid_symbol";
    if (m.versioned) return "unsupported_symbol_version";
    const auto& sym = m.symbols[r.symbol];
    if ((sym.info & 15) > 2 || ((sym.info >> 4) != 1 && (sym.info >> 4) != 2))
        return "unsupported_symbol";
    // Synthetic unversioned ELF scope in breadth-first dependency order.
    for (const auto& provider : plan.modules) {
        if (auto it = provider.exports.find(b.symbol); it != provider.exports.end()) {
            // JUMP_SLOT is a call even when the import has no declared type.
            // Function addresses loaded through GOT and absolute relocations
            // require the same executable backing as direct PLT calls.
            if ((r.type == 7 || (sym.info & 15) == 2) && !provider.callable(b.symbol))
                return "incompatible_callable";
            b.provider = provider.name;
            b.value = it->second;
            break;
        }
    }
    if (b.provider.empty()) {
        if (auto it = services.find(b.symbol); it != services.end()) {
            b.provider = "runtime";
            b.value = it->second;
        } else if (!sym.section && (sym.info >> 4) == 2) {
            // SHN_UNDEF + STB_WEAK supplies S = 0 after normal lookup.
            // R_X86_64_64 still adds A below, GLOB_DAT and JUMP_SLOT use S.
            b.provider = "undefined_weak";
            b.value = 0;
        } else {
            b.deferred = r.type == 7 && r.plt && !m.bind_now;
            return "unresolved_symbol";
        }
    }
    if (r.type == 1 && !add(b.value, r.addend, b.value)) return "relocation_overflow";
    return {};
}
}

void link(Plan& plan, const std::map<std::string, uint64_t>& services) {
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
            b.reason = resolve(plan, image, services, r, b);
            if (b.reason.empty() || b.deferred) {
                auto next = writes.lower_bound(b.target);
                if ((next != writes.end() && *next - b.target < 8) ||
                    (next != writes.begin() && b.target - *std::prev(next) < 8)) {
                    b.reason = "overlapping_relocations";
                    b.deferred = false;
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
