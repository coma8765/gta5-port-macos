#include "services/init_env.hpp"

#include <array>
#include <bit>

namespace ps5::services {
bool init_env_binding(const loader::Binding& b, uint64_t trap_pc) {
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
           b.symbol.starts_with("bzQExy189ZI#") && local(b.symbol[12]) &&
           b.symbol[13] == '#' && local(b.symbol[14]) &&
           matches(b.required) && matches(b.selected->identity);
}

bool init_env(cpu::GuestMemory& memory, const cpu::Registers& regs, uint64_t slot,
              uint64_t return_pc) {
    auto equals = [&](uint64_t address, uint64_t expected) {
        std::array<uint8_t, 8> bytes{};
        return memory.read(address, bytes) == cpu::CopyResult::ok &&
               std::bit_cast<uint64_t>(bytes) == expected;
    };
    std::array<uint8_t, 2> stub{};
    return (regs.rsp & 15) == 8 && equals(regs.rsp, return_pc) &&
           equals(slot, regs.rip - 1) &&
           memory.read(regs.rip - 1, stub) == cpu::CopyResult::ok &&
           stub == std::array<uint8_t, 2>{0xcc, 0xc3};
}
}
