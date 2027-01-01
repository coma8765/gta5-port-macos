#pragma once
#include "loader/native_image.hpp"
#include "services/allocation.hpp"

#include "ps5/cpu.hpp"
#include "ps5/loader.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// AnyPS5 7251c7a8 core/libs/prx/libc/src/ApplicationProcessParameters.cpp
// and ApplicationHeap.cpp. Addresses in this report include the main bias.
// No callback is called or registered by the parser.
struct ScopedProcess {
    uint64_t parameters{}, libc{}, heap{}, cxx{};
    uint64_t initialize{}, finalize{};
    // malloc, free, calloc, realloc, memalign, reallocalign, posix_memalign,
    // malloc_stats, malloc_stats_fast, malloc_usable_size.
    std::array<uint64_t, 10> allocator{};
    std::array<uint64_t, 12> operators{};
    uint32_t compiled_sdk = UINT32_MAX;

    // C++ v3 offsets 0x10..0x68, verified against the libc operator export
    // thunks and claimore22/ps5rs 6122a08e data/stubs/by_library/libc.txt.
    static constexpr std::array<std::string_view, 12> operator_nids{
        "fJnpuVVBbKk", "ryUxD-60bKM", "hdm0YfMa7TQ", "Jh5qUcwiSEk", // new, new[], each plain then nothrow
        "z+P+xCnWLBk", "McsGnqV6yRE", "MLWl90SFWNE", "m-fSo3EbxNA", // delete, delete[]
        "lYDzBVE5mZs", "7VPIYFpwU2A", "FOt55ZNaVJk", "7lCihI18N9I"  // sized delete, sized delete[]
    };

    uint64_t replacement(std::string_view nid) const {
        if (nid == "bzQExy189ZI") return initialize;
        constexpr std::array<std::string_view, 7> heap_nids{
            malloc_nid, free_nid, calloc_nid, realloc_nid, memalign_nid, reallocalign_nid, posix_memalign_nid};
        for (size_t i = 0; i < heap_nids.size(); ++i)
            if (nid == heap_nids[i]) return allocator[i];
        if (nid == malloc_stats_fast_nid) return allocator[8];
        for (size_t i = 0; i < operator_nids.size(); ++i)
            if (nid == operator_nids[i]) return operators[i];
        return 0;
    }
};

// Use the checked loader plan and the same immutable main file. Pass memory
// after relocation to additionally check that the guest sees the same words.
inline ScopedProcess scoped_process(const loader::Plan& plan, std::span<const uint8_t> file,
                                    cpu::GuestMemory* memory = nullptr) {
    constexpr uint64_t limit = 1ull << 47;
    auto require = [](bool ok, const char* reason) {
        if (!ok) throw std::runtime_error(reason);
    };
    // Static evidence only. The caller must still enforce startup blockers.
    require(!plan.modules.empty(), "invalid_scoped_process_plan");
    const auto& image = plan.modules.front();
    const auto& m = image.module;
    const auto bias = image.bias;
    require(loader::native_image(m) && m.elf_type == 0xfe10 && m.abi == 0x209 &&
            m.entry_size == file.size() && bias < limit && !(bias % 8),
            "invalid_scoped_process_image");

    auto get = [&]<class T = uint64_t>(uint64_t offset, T value = {}) {
        static_assert(std::endian::native == std::endian::little);
        require(offset <= file.size() && sizeof(T) <= file.size() - offset, "truncated_scoped_process");
        std::memcpy(&value, file.data() + offset, sizeof(T));
        return value;
    };
    auto offset = [&](uint64_t addr, uint64_t size, bool code = false) {
        require(addr >= bias && addr < limit && size <= limit - addr, "invalid_scoped_process_address");
        for (const auto& s : m.segments) {
            if (s.vaddr > addr - bias || size > s.filesz) continue;
            const auto delta = addr - bias - s.vaddr;
            if (delta > s.filesz - size) continue;
            require(s.offset <= file.size() && s.filesz <= file.size() - s.offset &&
                    (code ? (s.flags & 3) == 1 : (s.flags & 5) == 4), "invalid_scoped_process_segment");
            return s.offset + delta;
        }
        throw std::runtime_error("unbacked_scoped_process_address");
    };

    ScopedProcess result;
    require(get(m.elf_offset, uint32_t{}) == 0x464c457f && get(m.elf_offset + 7, uint16_t{}) == m.abi &&
            get(m.elf_offset + 16, uint16_t{}) == m.elf_type && get(m.elf_offset + 24) == m.entry, "invalid_scoped_process_image");
    const auto relative = get(m.elf_offset + 32);
    require(relative <= file.size() - m.elf_offset, "invalid_scoped_process_headers");
    const auto ph = m.elf_offset + relative;
    require(get(m.elf_offset + 54, uint16_t{}) == 56 && get(m.elf_offset + 56, uint16_t{}) == m.program_headers &&
            ph <= file.size() && m.program_headers * 56u <= file.size() - ph, "invalid_scoped_process_headers");
    uint64_t extent{};
    for (size_t i = 0; i < m.program_headers; ++i) {
        const auto at = ph + i * 56;
        if (get(at, uint32_t{}) != 0x61000001) continue;
        require(!extent, "duplicate_scoped_process");
        extent = get(at + 32);
        const auto vaddr = get(at + 16);
        require(extent >= 0x40 && extent <= get(at + 40) && vaddr < limit - bias && !(vaddr % 8),
                "invalid_scoped_process_header");
        result.parameters = bias + vaddr;
        const auto backing = loader::native_backing(m, file, vaddr, extent, get(at + 8),
                                                    "scoped_process_backing_mismatch");
        require(offset(result.parameters, extent) == backing, "scoped_process_backing_mismatch");
    }
    require(extent && result.parameters, "missing_scoped_process");

    // A callback or table pointer must have one complete, non-PLT RELATIVE
    // relocation. Reject competing writes even if their final bytes agree.
    auto word = [&](uint64_t addr, bool pointer = false, bool nullable = false) {
        require(!(addr % 8), "unaligned_scoped_process_word");
        uint64_t value = get(offset(addr, 8));
        const auto target = addr - bias;
        bool found = false;
        auto relocation = [&](uint64_t start, int64_t addend, bool relative) {
            if ((start > target ? start - target : target - start) >= 8) return;
            require(pointer && !found && start == target && relative && addend >= 0 &&
                    uint64_t(addend) < limit - bias, "invalid_scoped_process_relocation");
            found = true;
            value = bias + uint64_t(addend);
        };
        if (m.compact_relative) {
            auto it = std::ranges::lower_bound(m.relative, target < 8 ? 0 : target - 7, {}, &loader::Relative::vaddr);
            for (; it != m.relative.end() && it->vaddr < target + 8; ++it)
                relocation(it->vaddr, it->addend, true);
        }
        for (const auto& r : m.relocations)
            relocation(r.vaddr, r.addend, r.type == 8 && !r.plt && !r.symbol);
        require(!pointer || (found && value) || (nullable && !found && !value), "missing_scoped_process_relocation");
        if (memory) {
            std::array<uint8_t, 8> bytes{};
            require(memory->read(addr, bytes) == cpu::CopyResult::ok && std::bit_cast<uint64_t>(bytes) == value,
                    "scoped_process_memory_mismatch");
        }
        return value;
    };
    auto callback = [&](uint64_t at) {
        const auto pc = word(at, true, true);
        if (pc) offset(pc, 1, true);
        return pc;
    };

    const auto size = word(result.parameters);
    require(size >= 0x40 && size <= extent && uint32_t(word(result.parameters + 8)) == 0x4942524f,
            "invalid_scoped_process_parameters");
    result.compiled_sdk = get(offset(result.parameters + 0x10, 4), uint32_t{});
    result.libc = word(result.parameters + 0x38, true);
    const auto libc_size = word(result.libc);
    const auto version = word(result.libc + 8);
    require(libc_size >= 0x40 && uint32_t(version) >= 2 && (version >> 32) == 1,
            "invalid_scoped_libc_parameters");
    offset(result.libc, libc_size);
    // The heap bootstrap is separate from the application's _init_env call.
    // Pass result.parameters to ScopedCxx for its process-parameter path.
    result.heap = word(result.libc + 0x30, true);
    result.cxx = word(result.libc + 0x38, true);
    offset(result.heap, 0x78);
    offset(result.cxx, 0xc0);
    require(word(result.heap) == 0x78 && word(result.heap + 8) == 2 && !word(result.heap + 0x70),
            "unsupported_scoped_heap_table");
    result.initialize = callback(result.heap + 0x10);
    result.finalize = callback(result.heap + 0x18);
    for (size_t i = 0; i < result.allocator.size(); ++i)
        result.allocator[i] = callback(result.heap + 0x20 + i * 8);
    require(word(result.cxx) == 0xc0 && word(result.cxx + 8) == 3, "unsupported_scoped_cxx_table");
    for (size_t i = 0; i < result.operators.size(); ++i)
        result.operators[i] = callback(result.cxx + 0x10 + i * 8);
    for (size_t i = 0x70; i < 0xc0; i += 8)
        require(!word(result.cxx + i), "unsupported_scoped_aligned_operators");
    // Empty tables request the platform allocator. A replacement may omit
    // the four v3 sized deletes as a group. Leave their callback slots null.
    constexpr size_t first_sized_delete = 8;
    std::span<const uint64_t> required = result.operators;
    if (std::ranges::all_of(required.subspan(first_sized_delete), [](uint64_t pc) { return !pc; }))
        required = required.first(first_sized_delete);
    const bool installed = result.initialize != 0;
    const auto consistent = [installed](uint64_t pc) { return bool(pc) == installed; };
    require(consistent(result.finalize) && std::ranges::all_of(result.allocator, consistent) &&
            std::ranges::all_of(required, consistent), "missing_scoped_process_relocation");
    return result;
}
}
