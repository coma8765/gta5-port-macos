#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace ps5::loader {
struct Segment {
    uint64_t offset, vaddr, filesz, memsz;
    uint32_t flags;
};

struct Relative {
    uint64_t vaddr;
    int64_t addend;
};

struct Module {
    uint64_t entry{}, elf_offset{}, entry_size{};
    uint16_t wrapper_records{}, elf_type{}, program_headers{};
    std::string module_kind;
    std::vector<Segment> segments;
    std::optional<Segment> tls;
    std::vector<std::string> dependencies;
    std::map<uint32_t, size_t> relocation_counts;
    std::vector<Relative> relative;
};

// Minimal synthetic process stack. argc, argv terminator, envp terminator,
// AT_NULL pair and a padding word. No guest pointers alias host memory.
struct Stack {
    std::array<uint64_t, 6> words{};
    uint64_t pointer = 0x7fff0000 - sizeof(words);
};

Module inspect(std::span<const uint8_t> file, bool main_program = true);
}
