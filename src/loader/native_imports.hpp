#pragma once
#include "loader/relocation_inventory.hpp"
#include "ps5/loader.hpp"

namespace ps5::loader {
// Static entry-module observations only. Never produces providers or bindings.
struct NativeImportCounts {
    size_t referenced{}, dependencies{}, libraries{}, exact{}, missing{}, incompatible{};
    size_t eager{}, eager_unmatched{};
};

inline NativeImportCounts compare_native_imports(const NativeImports& imports,
                                                std::span<const NativeDependency> catalog) {
    NativeImportCounts counts{imports.symbols.size(), imports.modules.size(), imports.libraries.size()};
    for (const auto& symbol : imports.symbols) {
        const auto& module = imports.modules.at(symbol.module);
        const auto& library = imports.libraries.at(symbol.library);
        bool known = false, exact = false;
        for (const auto& provider : catalog) {
            for (const auto& offer : provider.exports) {
                if (offer.nid != symbol.nid) continue;
                known = true;
                if (provider.dependency == module.dependency && provider.module == module.name &&
                    provider.library == library.name && provider.abi == imports.abi &&
                    provider.module_bits == module.version && provider.library_bits == library.version &&
                    ((symbol.type == 2 && offer.kind == SymbolKind::function) ||
                     (symbol.type == 1 && offer.kind == SymbolKind::data)))
                    exact = true;
            }
        }
        if (symbol.eager) {
            ++counts.eager;
            if (!exact) ++counts.eager_unmatched;
        }
        if (exact) ++counts.exact;
        else if (known) ++counts.incompatible;
        else ++counts.missing;
    }
    return counts;
}
}
