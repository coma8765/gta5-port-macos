#pragma once
#include "loader/relocation_inventory.hpp"
#include "ps5/loader.hpp"

namespace ps5::loader {
// Static entry-module observations only. Never produces providers or bindings.
struct NativeImportCounts {
    size_t referenced{}, dependencies{}, libraries{}, exact{}, missing{}, incompatible{}, ambiguous{};
    size_t eager{}, eager_unmatched{};
};

inline NativeImportCounts compare_native_imports(const NativeImports& imports,
                                                std::span<const NativeDependency> catalog) {
    NativeImportCounts counts{imports.symbols.size(), imports.modules.size(), imports.libraries.size()};
    for (const auto& symbol : imports.symbols) {
        const auto& module = imports.modules.at(symbol.module);
        const auto& library = imports.libraries.at(symbol.library);
        bool known = false;
        size_t matches = 0;
        for (const auto& provider : catalog) {
            for (const auto& offer : provider.exports) {
                if (offer.nid != symbol.nid) continue;
                known = true;
                if (provider.dependency == module.dependency && provider.module == module.name &&
                    provider.library == library.name && provider.abi == imports.abi &&
                    provider.module_bits == module.version && provider.library_bits == library.version &&
                    offer.convention == native_convention(offer.kind) &&
                    ((symbol.type == 2 && offer.kind == SymbolKind::function) ||
                     (symbol.type == 1 && offer.kind == SymbolKind::data)))
                    ++matches;
            }
        }
        if (symbol.eager) {
            ++counts.eager;
            if (matches != 1) ++counts.eager_unmatched;
        }
        if (matches > 1) ++counts.ambiguous;
        else if (matches == 1) ++counts.exact;
        else if (known) ++counts.incompatible;
        else ++counts.missing;
    }
    return counts;
}
}
