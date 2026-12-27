#pragma once
#include "ps5/cpu.hpp"
#include "ps5/loader.hpp"

#include <bit>

namespace ps5::services {
// The loader has qualified the export and its extent. Check the installed
// relocation and the actual target through the guest data view, even for
// interior vtable pointers. Never use a privileged loader read here.
inline void verify_runtime_objects(cpu::GuestMemory& memory, const loader::Plan& plan) {
    for (const auto& b : plan.bindings) {
        if (!b.selected || b.selected->source != loader::ProviderSource::runtime ||
            b.selected->identity.kind != loader::SymbolKind::data) continue;
        std::array<uint8_t, 8> slot{};
        uint8_t byte{};
        if (!b.target || !b.value || b.addend < 0 || b.selected->address > UINT64_MAX - uint64_t(b.addend) ||
            b.value != b.selected->address + uint64_t(b.addend) ||
            memory.read(b.target, slot) != cpu::CopyResult::ok || std::bit_cast<uint64_t>(slot) != b.value ||
            memory.read(b.value, {&byte, 1}) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_runtime_object");
    }
}
}
