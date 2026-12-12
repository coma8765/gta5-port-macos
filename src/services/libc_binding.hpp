#pragma once
#include "ps5/loader.hpp"

namespace ps5::services {
inline bool libc_function_binding(const loader::Binding& b, uint64_t trap_pc, std::string_view nid) {
    // Local module/library indices belong to the importer. Match both full
    // identities after the loader has qualified those indices.
    auto local = [](char c) { return c >= 'A' && c <= 'Z'; };
    auto matches = [&](const loader::SymbolIdentity& id) {
        return id.module == "libc.prx" && id.abi == 0x209 && id.version == "257/1" &&
               id.kind == loader::SymbolKind::function && id.identifier == b.symbol;
    };
    return b.type == 7 && !b.addend && !b.deferred && b.value == trap_pc &&
           b.decision == loader::BindingDecision::bound && b.selected &&
           b.selected->source == loader::ProviderSource::runtime &&
           b.selected->address == trap_pc && b.symbol.size() == 15 &&
           nid.size() == 11 && b.symbol.starts_with(nid) && b.symbol[11] == '#' && local(b.symbol[12]) &&
           b.symbol[13] == '#' && local(b.symbol[14]) &&
           matches(b.required) && matches(b.selected->identity);
}
}
