#pragma once

#include "runtime/agc_submit.hpp"
#include "services/scoped_map.hpp"

namespace ps5::runtime::live_profile {
// The paused scoped dispatcher has qualified the catalog, live relocation
// and saved continuation. Accept both eager and PLT function references.
inline gpu::SubmissionCapture scoped_submit(cpu::Engine& engine, const services::ScopedMap& mappings,
                                             const loader::Binding& b, uint64_t pc, uint64_t caller,
                                             const cpu::Registers& args) {
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    const auto matches = [&](const loader::SymbolIdentity& id) {
        return id.module == "libSceAgcDriver.prx" && id.abi == 0x209 && id.version == "257/1" &&
               id.kind == loader::SymbolKind::function && id.identifier == b.symbol;
    };
    if (!pc || pc == UINT64_MAX || !caller || caller == UINT64_MAX || !b.target ||
        b.deferred || b.addend || (b.type != 1 && b.type != 6 && b.type != 7) ||
        b.decision != loader::BindingDecision::bound || b.value != pc || !b.selected ||
        b.selected->source != loader::ProviderSource::runtime || b.selected->address != pc ||
        b.symbol.size() != 15 || !b.symbol.starts_with(submit_dcb_nid) ||
        b.symbol[11] != '#' || b.symbol[13] != '#' ||
        alphabet.find(b.symbol[12]) == alphabet.npos || alphabet.find(b.symbol[14]) == alphabet.npos ||
        !matches(b.required) || !matches(b.selected->identity))
        throw std::invalid_argument("invalid_submit_dcb_site");

    const auto ranges = read_submit_dcb(engine, pc, args);
    const auto [address, size] = ranges.commands;
    if (!mappings.owns_virtual(address, size)) {
        gpu::Error error{"unowned_dcb_range", 0, address, size, "metadata"};
        error.queue_id = ranges.queue_id;
        error.submit_pc = pc;
        error.draw_index = 0;
        throw error;
    }
    // First submission only. Stop with owned bytes before any guest return,
    // GPU execution, fence update or display retirement.
    return snapshot_submission(engine.memory(), gpu::Origin::live, pc, 1, ranges);
}
}
