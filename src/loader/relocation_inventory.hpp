#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <span>

namespace ps5::loader {
// Descriptive entry-module evidence only. Never supplies records to the linker.
struct RelocationInventory {
    std::map<uint32_t, size_t> rela, plt;
};

RelocationInventory count_relocations(std::span<const uint8_t> file);
}
