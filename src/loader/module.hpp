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
    uint64_t align{};
};

// Bound both the per-image RELA + PLT scan (48 MiB) and plan-wide compact targets (32 MiB).
inline constexpr size_t relocation_scan_limit = 1u << 21;

struct Relative {
    uint64_t vaddr;
    int64_t addend;
    // ELF R_X86_64_RELATIVE stores B + A modulo 2^64.
    uint64_t value(uint64_t bias) const { return bias + uint64_t(addend); }
};

struct Relocation {
    uint64_t vaddr;
    int64_t addend;
    uint32_t type, symbol;
    bool plt;
};

struct Symbol {
    std::string name;
    uint64_t value, size;
    uint16_t section;
    uint8_t info, visibility;
};

struct CandidateStartup {
    std::optional<Segment> tls;
    std::optional<uint64_t> init, init_array;
    uint64_t init_array_size;
    bool unsupported_preinit;
};

// Observed native definition tags only. IDs belong to the defining
// image and cannot be matched directly to another image's import IDs.
struct NativeExports {
    struct Tag {
        std::string name;
        uint16_t version{};
    };
    Tag module; // Defining module ID 0.
    std::map<uint8_t, Tag> libraries;
};

struct Candidate {
    std::string dependency, path, reason, soname;
    uint16_t abi{};
    std::vector<std::string> dependencies;
    size_t exports{};
    std::optional<CandidateStartup> startup; // Observed metadata only, even on rejected images.
    uint16_t elf_type{};
    std::optional<NativeExports> native_exports;
};

// Untrusted tag evidence. An opt-in profile must independently match both
// string-table names, the dependency and the exact version bits.
struct ImportHint {
    std::string suffix;
    uint16_t module_bits, library_bits;
    std::string module, library;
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
    std::string soname;
    uint16_t abi{}; // ELF OS ABI and ABI version, low byte first
    bool bind_now{}, versioned{}, has_initializers{};
    // Virtual addresses before load bias. Array contents need relocation.
    std::optional<uint64_t> init, init_array;
    uint64_t init_array_size{};
    std::map<std::string, ImportHint> import_hints;
    size_t import_tag_count{};
    bool unsupported_preinit{};
    std::vector<Symbol> symbols; // ELF symbol index order, including STN_UNDEF
    std::vector<Relocation> relocations;
    std::vector<Candidate> candidates; // paths considered for each DT_NEEDED
    std::string symbol_error;
    // Large ordinary RELA tables keep type 8 only in relative (sorted by
    // unbiased target). All other records still have one Binding apiece.
    bool compact_relative{};
    // Optional discovery evidence only. Neither flag changes runtime binding.
    bool ambiguous_symbols{};
    std::optional<Segment> eh_frame_hdr;
    std::optional<NativeExports> native_exports;
    // Only loadable plugins have a checked unload sequence.
    std::optional<uint64_t> fini, fini_array;
    uint64_t fini_array_size{};
};

// Minimal synthetic process stack. argc, argv terminator, envp terminator,
// AT_NULL pair and a padding word. No guest pointers alias host memory.
struct Stack {
    std::array<uint64_t, 6> words{};
    uint64_t pointer = 0x7fff0000 - sizeof(words);
};

Module inspect(std::span<const uint8_t> file, bool main_program = true);
}
