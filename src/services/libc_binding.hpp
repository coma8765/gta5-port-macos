#pragma once
#include "ps5/loader.hpp"

namespace ps5::services {
inline bool resolved_function_binding(const loader::Binding& b, uint64_t trap_pc,
                                     std::string_view module, std::string_view nid) {
    // Local module/library indices belong to the importer. Match both full
    // identities after the loader has qualified those indices.
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    auto local = [&](char c) { return alphabet.find(c) != alphabet.npos; };
    auto matches = [&](const loader::SymbolIdentity& id) {
        return id.module == module && id.abi == 0x209 && id.version == "257/1" &&
               id.kind == loader::SymbolKind::function && id.identifier == b.symbol;
    };
    return (b.type == 1 || b.type == 6 || b.type == 7) && !b.addend && !b.deferred && b.value == trap_pc &&
           b.decision == loader::BindingDecision::bound && b.selected &&
           b.selected->source == loader::ProviderSource::runtime &&
           b.selected->address == trap_pc && b.symbol.size() == 15 &&
           nid.size() == 11 && b.symbol.starts_with(nid) && b.symbol[11] == '#' && local(b.symbol[12]) &&
           b.symbol[13] == '#' && local(b.symbol[14]) &&
           matches(b.required) && matches(b.selected->identity);
}

// The staged launcher additionally requires a PLT slot and uppercase local IDs.
inline bool runtime_function_binding(const loader::Binding& b, uint64_t trap_pc,
                                     std::string_view module, std::string_view nid) {
    auto local = [](char c) { return c >= 'A' && c <= 'Z'; };
    return b.type == 7 && resolved_function_binding(b, trap_pc, module, nid) &&
           local(b.symbol[12]) && local(b.symbol[14]);
}

inline bool libc_function_binding(const loader::Binding& b, uint64_t trap_pc, std::string_view nid) {
    return runtime_function_binding(b, trap_pc, "libc.prx", nid);
}
}
