#pragma once

#include "cpu/native_program.hpp"
#include "ps5/loader.hpp"
#include "runtime/module_read.hpp"
#include "runtime/selected_executable.hpp"

namespace ps5::runtime {
struct NativeText {
    struct Range {
        uint64_t base;
        content::Bytes bytes;
        std::string sha256;
    };
    content::Bytes snapshot;
    std::optional<loader::Segment> unwind_load;
    loader::Mapping image;
    uint64_t entry{};
    std::string executable_sha256;
    std::vector<Range> ranges;

    const Range& single_range() const {
        // The live worker maps each PT_LOAD separately. FexMemory::immutable
        // requires one host allocation even for adjacent guest addresses.
        if (ranges.size() != 1) throw std::runtime_error("unsupported_text_layout");
        return ranges.front();
    }
};

// The picker pins the entire file. The owner validates the effective RX bytes
// again at admission. Both digests derive from the same bounded snapshot.
inline NativeText native_text(const content::Tree& tree, std::optional<std::string_view> selected = {},
                              loader::NativeImports* imports = nullptr,
                              content::Bytes* tables = nullptr) {
    const auto entry = content::describe(tree).entry;
    NativeText text;
    text.snapshot = read_entry_snapshot(tree, entry);
    const auto& file = text.snapshot;
    text.executable_sha256 = source_sha256(file);
    if (selected && *selected != text.executable_sha256)
        throw std::runtime_error("selected_executable_changed");
    text.image = loader::inspect_main(entry, file, imports);
    const auto& image = text.image;
    text.entry = image.bias + image.module.entry;
    uint64_t remaining = cpu::arm_native::max_text_bytes;
    bool found = false;
    for (const auto& segment : image.module.segments) {
        const bool readonly = segment.flags == 4 && (tables || image.module.eh_frame_hdr);
        if ((!readonly && !(segment.flags & 1)) || !segment.filesz) continue;
        const auto base = image.bias + segment.vaddr;
        // Startup maps each executable segment in whole guest pages. Never
        // let a byte-disjoint writable neighbour share the same page.
        constexpr uint64_t page = 4096;
        const auto begin = segment.vaddr & ~(page - 1);
        const auto end = (segment.vaddr + segment.memsz + page - 1) & ~(page - 1);
        bool shared = false;
        for (const auto& other : image.module.segments)
            if (&other != &segment && other.memsz && other.vaddr < end &&
                begin < other.vaddr + other.memsz)
                shared = true;
        if (readonly) {
            // Only isolated, file-backed R pages from this loader snapshot.
            // No writable relocation or zero-fill can supply a table word.
            constexpr size_t cap = 64u << 20;
            if (shared || segment.vaddr != begin || segment.offset > file.size() ||
                segment.filesz > file.size() - segment.offset) continue;
            const auto& header = image.module.eh_frame_hdr;
            if (header && header->vaddr >= segment.vaddr && header->filesz <= segment.filesz &&
                header->vaddr - segment.vaddr <= segment.filesz - header->filesz)
                text.unwind_load = segment;
            if (!tables || tables->size() + 16 + segment.filesz > cap) continue;
            for (uint64_t word : {uint64_t(base), uint64_t(segment.filesz)})
                for (unsigned shift = 0; shift < 64; shift += 8)
                    tables->push_back(static_cast<uint8_t>(word >> shift));
            const auto bytes = std::span(file).subspan(segment.offset, segment.filesz);
            tables->insert(tables->end(), bytes.begin(), bytes.end());
            continue;
        }
        if (!cpu::arm_native::valid_text_range(base, segment.filesz) ||
            segment.filesz > remaining || segment.offset > file.size() ||
            segment.filesz > file.size() - segment.offset)
            throw std::runtime_error("invalid_text_range");
        if (image.module.elf_type == 0xfe10 && begin != segment.vaddr)
            throw std::runtime_error("unsupported_text_alignment");
        if (shared) throw std::runtime_error("shared_text_page");
        remaining -= segment.filesz;
        // Mapping validation rejects W+X and requires every relocation to
        // write wholly inside a writable segment, leaving file-backed X intact.
        const auto bytes = std::span(file).subspan(segment.offset, segment.filesz);
        text.ranges.push_back({base, {bytes.begin(), bytes.end()}, source_sha256(bytes)});
        found |= text.entry >= base && text.entry - base < segment.filesz;
    }
    if (!found) throw std::runtime_error("invalid_entry");
    return text;
}
}
