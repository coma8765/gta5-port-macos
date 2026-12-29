#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ps5::loader {
inline constexpr std::string_view native_alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";

// Descriptive entry-module evidence only. Never supplies records to the linker.
struct RelocationInventory {
    std::map<uint32_t, size_t> rela, plt;
};

// Opt-in parsed evidence, shared by inventory and scoped qualification.
// The linker must independently qualify catalog entries before binding.
struct NativeImports {
    struct Tag {
        std::string name, dependency;
        uint16_t version;
    };
    struct Reference {
        std::string nid;
        uint8_t library, module, type;
        bool eager;
        uint32_t symbol_index;
    };
    std::map<uint8_t, Tag> modules, libraries;
    std::vector<Reference> symbols;
    uint16_t abi{};
    bool valid{};
};

RelocationInventory count_relocations(std::span<const uint8_t> file, NativeImports& imports);

RelocationInventory count_relocations(std::span<const uint8_t> file);
}
