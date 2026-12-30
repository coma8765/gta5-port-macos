#pragma once

#include <algorithm>
#include "cpu/native_program.hpp"
#include "loader/internal.hpp"
#include "runtime/module_read.hpp"
#include "runtime/scoped_reservations.hpp"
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

inline void extract_native_ranges(NativeText& text, content::Bytes* tables) {
    const auto& file = text.snapshot;
    const auto& image = text.image;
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
        if ((image.module.elf_type == 0xfe10 || image.module.elf_type == 0xfe18) &&
            begin != segment.vaddr)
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
}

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
    text.entry = text.image.bias + text.image.module.entry;
    extract_native_ranges(text, tables);
    return text;
}

// Hold only application snapshots alongside the main executable. The loader
// and emitter must see identical bytes even if the source changes mid-read.
inline void native_libraries(const content::Tree& tree, const NativeText& main, auto catalog, auto emit) {
    if (main.image.module.elf_type != 0xfe10) return;
    auto requested = [&](const std::string& dep) {
        return dep.ends_with(".prx") && tree.stat("Media/Modules/" + dep).has_value();
    };
    if (std::ranges::none_of(main.image.module.dependencies, requested)) return;
    uint64_t remaining = module_read_budget - main.snapshot.size();
    // Use the same backing as a scoped session when selecting providers.
    // Standalone library inspection also supports trees without libc.
    constexpr std::string_view libc_path = "sce_module/libc.prx";
    auto libc = read_planned_module(tree, libc_path, remaining);
    std::optional<services::NativeObjects> objects;
    if (libc) objects.emplace(*libc, live_profile::object_base);
    std::map<std::string, content::Bytes, std::less<>> files;
    auto images = loader::inspect_application_mappings(main.image.name,
        [&](std::string_view path) -> std::optional<content::Bytes> {
            if (path == main.image.name) return main.snapshot;
            if (path == libc_path) return std::move(libc);
            auto data = read_planned_module(tree, path, remaining);
            if (data && path.starts_with("Media/Modules/")) files.emplace(path, *data);
            return data;
        }, catalog(objects ? &*objects : nullptr));
    if (files.empty()) throw std::runtime_error("application_discovery_unavailable");
    for (const auto& image : images)
        for (const auto& dep : image.module.dependencies)
            if (requested(dep) && !files.contains("Media/Modules/" + dep))
                throw std::runtime_error("unverified_application_library");

    for (size_t i = 1; i < images.size(); ++i) {
        NativeText text;
        text.image = std::move(images[i]);
        const auto& image = text.image;
        text.snapshot = std::move(files.at(image.name));
        text.executable_sha256 = source_sha256(text.snapshot);
        if (image.module.init) text.entry = image.bias + *image.module.init;
        else if (!image.functions.empty()) text.entry = image.exports.at(*image.functions.begin());
        else throw std::runtime_error("invalid_entry");
        content::Bytes tables;
        extract_native_ranges(text, &tables);
        emit(i, text, tables);
    }
}
}
