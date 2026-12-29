#include "loader/initializers.hpp"

#include <algorithm>
#include <stdexcept>

namespace ps5::loader {
std::vector<Constructor> resolve_initializers(const Plan& plan, std::span<const ModuleStartup> steps,
                                              bool finalize, const std::function<uint64_t(uint64_t)>& read) {
    std::string_view current;
    auto require = [&](bool valid, const char* reason) {
        if (!valid && !read) throw std::runtime_error(std::string(current) + ":" + reason);
        if (!valid) throw std::runtime_error(reason);
    };
    std::map<std::string_view, const Mapping*> images;
    std::map<uint64_t, const Binding*> writes;
    for (const auto& image : plan.modules) images.emplace(image.name, &image);
    for (const auto& b : plan.bindings) writes.emplace(b.target, &b);

    std::vector<Constructor> calls;
    std::set<uint64_t> scheduled;
    auto append = [&](const Mapping& owner, uint64_t address) {
        require(calls.size() < 128, "initializer_limit");
        require(std::ranges::any_of(owner.module.segments, [&](auto s) {
            const auto base = owner.bias + s.vaddr;
            return (s.flags & 1) && address >= base && address - base < s.filesz;
        }), "invalid_initializer");
        // Direct and relative targets can lack a dynamic symbol. Reject
        // known object storage unless a validated function starts here too.
        const auto offset = address - owner.bias;
        const bool data = std::ranges::any_of(owner.module.symbols, [&](const auto& sym) {
            return sym.section && sym.section < 0xff00 && (sym.info & 15) == 1 &&
                   (offset == sym.value || (offset > sym.value && offset - sym.value < sym.size));
        });
        if (data) {
            require(std::ranges::any_of(owner.functions, [&](const auto& name) {
                return owner.callable(name) == address;
            }), "invalid_initializer");
        }
        // Resolve aliases after relocation, including cross-module references.
        require(scheduled.insert(address).second, "duplicate_initializer");
        calls.push_back({address, owner.name});
    };
    for (const auto& step : steps) {
        if (step.owner == InitializerOwner::none) continue;
        require(step.owner == InitializerOwner::loader, "unexpected_initializer_owner");
        const auto& image = plan.modules.at(step.index);
        current = image.name;
        const auto& m = image.module;
        const auto direct = finalize ? m.fini : m.init;
        const auto array = finalize ? m.fini_array : m.init_array;
        const auto size = finalize ? m.fini_array_size : m.init_array_size;
        if (direct) append(image, image.bias + *direct);
        if (!array) continue;
        for (uint64_t offset = 0; offset < size; offset += 8) {
            const auto slot = image.bias + *array + offset;
            auto verify = [&](uint64_t target) {
                require(!read || read(slot) == target, "invalid_initializer");
                return target;
            };
            if (m.compact_relative) {
                const auto offset = slot - image.bias;
                const auto it = std::ranges::lower_bound(m.relative, offset - std::min<uint64_t>(offset, 7),
                                                         {}, &Relative::vaddr);
                if (it != m.relative.end() && it->vaddr < offset + 8) {
                    require(it->vaddr == offset, "invalid_initializer");
                    append(image, verify(it->value(image.bias)));
                    continue;
                }
            }
            // Partial writes must not turn a symbol relocation into an
            // apparently unrelocated pointer. Each binding writes 8 bytes.
            auto it = writes.lower_bound(slot >= 7 ? slot - 7 : 0);
            if (it == writes.end() || it->first >= slot + 8) {
                require(bool(read), "invalid_initializer");
                append(image, read(slot));
                continue;
            }
            const auto& b = *it->second;
            require(b.target == slot, "invalid_initializer");
            const auto address = verify(b.value);
            if (b.decision == BindingDecision::relative) {
                append(image, address);
                continue;
            }
            require(b.decision == BindingDecision::bound && b.selected &&
                    b.selected->source == ProviderSource::guest &&
                    b.selected->identity.kind == SymbolKind::function &&
                    b.selected->address == address, "invalid_initializer");
            require(images.contains(b.provider), "invalid_initializer");
            const auto& owner = *images.at(b.provider);
            require(owner.callable(b.symbol) == address, "invalid_initializer");
            append(owner, address);
        }
    }
    if (finalize) std::ranges::reverse(calls);
    return calls;
}
}
