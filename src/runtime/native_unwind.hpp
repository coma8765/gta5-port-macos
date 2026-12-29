#pragma once

#include "loader/native_image.hpp"
#include "runtime/native_text.hpp"

#include <map>

namespace ps5::runtime {
inline constexpr size_t native_unwind_limit = 500000;

// Accept only the x86-64 v1 zR layout. Check the binary search table against
// independently walked record boundaries and PC-relative FDE ranges. Never
// execute CFI or follow personality/LSDA pointers.
inline std::string_view unwind_starts(const NativeText& text, auto add) {
    const auto& m = text.image.module;
    if (!m.eh_frame_hdr) return "no-unwind-header";
    const auto& h = *m.eh_frame_hdr;
    constexpr auto unsupported = "unwind-unsupported";
    const auto& load = text.unwind_load;
    if (!load || h.flags != 4 || h.filesz < 12 || h.filesz > h.memsz) return unsupported;
    const auto header = h.vaddr - load->vaddr;
    try {
        if (loader::native_backing(m, text.snapshot, h.vaddr, h.filesz, h.offset,
                                   "unbacked_unwind") != load->offset + header)
            return unsupported;
    } catch (const std::runtime_error&) {
        return unsupported;
    }
    auto data = std::span(text.snapshot).subspan(load->offset, load->filesz);
    auto word = [&](size_t at) {
        uint32_t v;
        std::memcpy(&v, data.data() + at, sizeof(v));
        return v;
    };
    auto relative = [&](uint64_t base, size_t at, uint64_t& result) {
        return !__builtin_add_overflow(base, int32_t(word(at)), &result);
    };
    // pcrel/sdata4, udata4 count, datarel/sdata4 pairs. The segment can
    // include bytes beyond the counted table, including the records themselves.
    const auto count = word(header + 8);
    if (word(header) != 0x3b031b01 || !count || count > native_unwind_limit ||
        count > (h.filesz - 12) / 8) return unsupported;
    uint64_t pos;
    if (!relative(header + 4, header + 4, pos) || pos >= data.size() ||
        (pos >= header && pos < header + 12 + 8ull * count)) return unsupported;
    const auto end = pos < header ? header : data.size();
    const auto& rx = text.single_range();
    const auto start = rx.base - text.image.bias;
    std::map<uint64_t, uint64_t> index;
    uint64_t previous = 0;
    for (size_t i = 0; i < count; ++i) {
        const auto at = header + 12 + 8*i;
        uint64_t pc, frame;
        if (!relative(h.vaddr, at, pc) || (i && pc <= previous) ||
            !relative(header, at + 4, frame) || frame < pos || frame >= end ||
            !index.emplace(frame, pc).second) return unsupported;
        previous = pc;
    }

    std::map<uint64_t, bool> common;
    std::vector<uint64_t> starts;
    constexpr uint8_t zr[] = {1, 'z', 'R', 0, 1, 0x78, 16, 1, 0x1b};
    while (pos < end) {
        if (end - pos < 4) return unsupported;
        const auto size = word(pos);
        if (!size) break;
        if (size < 4 || size > end - pos - 4) return unsupported;
        const auto back = word(pos + 4);
        if (!back) {
            if (common.size() >= count) return unsupported;
            common.emplace(pos, size >= 4 + sizeof(zr) &&
                                !std::memcmp(data.data() + pos + 8, zr, sizeof(zr)));
        } else {
            if (back > pos + 4) return unsupported;
            const auto cie = common.find(pos + 4 - back);
            const auto frame = index.find(pos);
            if (cie == common.end() || frame == index.end()) return unsupported;
            if (cie->second) {
                uint64_t pc;
                if (size < 13 || data[pos + 16] || !relative(load->vaddr + pos + 8, pos + 8, pc) ||
                    pc != frame->second || pc < start || pc - start >= rx.bytes.size())
                    return unsupported;
                const auto length = word(pos + 12);
                if (!length || length > rx.bytes.size() - (pc - start)) return unsupported;
                starts.push_back(pc);
            }
            index.erase(frame);
        }
        pos += 4ull + size;
    }
    // Publish nothing until every index entry matched a distinct FDE boundary.
    if (!index.empty()) return unsupported;
    for (auto pc : starts) add(text.image.bias + pc);
    return "unwind-index";
}
}
