#pragma once

#include "loader/native_image.hpp"
#include "runtime/native_text.hpp"
#include <algorithm>

namespace ps5::runtime {
// Accept only the x86-64 v1 zR layout. Check the binary search table against
// independently walked record boundaries and PC-relative FDE ranges. Never
// execute CFI or follow personality/LSDA pointers.
inline std::string_view unwind_starts(const NativeText& text, auto add) {
    const auto& m = text.image.module;
    if (!m.eh_frame_hdr) return "no-unwind-header";
    const auto& h = *m.eh_frame_hdr;
    constexpr auto unsupported = "unwind-unsupported";
    if (h.flags != 4 || h.filesz < 12 || h.filesz > h.memsz || h.filesz > 12 + 8 * 500000)
        return unsupported;
    auto load = std::ranges::find_if(m.segments, [&](const auto& s) {
        return s.flags == 4 && h.vaddr >= s.vaddr && s.filesz >= h.filesz &&
               h.vaddr - s.vaddr <= s.filesz - h.filesz;
    });
    if (load == m.segments.end()) return unsupported;
    try {
        loader::native_backing(m, text.snapshot, h.vaddr, h.filesz, h.offset, "unbacked_unwind");
    } catch (const std::runtime_error&) {
        return unsupported;
    }
    auto data = std::span(text.snapshot).subspan(load->offset, load->filesz);
    auto word = [&](size_t at) {
        uint32_t v;
        std::memcpy(&v, data.data() + at, sizeof(v));
        return v;
    };
    const auto header = h.vaddr - load->vaddr;
    const auto count = word(header + 8);
    // pcrel/sdata4, udata4 count, datarel/sdata4 pairs.
    if (word(header) != 0x3b031b01 || h.filesz != 12 + 8ull * count) return unsupported;
    auto pos = header + 4 + int32_t(word(header + 4));
    if (pos < header + h.filesz || pos >= data.size()) return unsupported;
    const auto& rx = text.single_range();
    const auto start = rx.base - text.image.bias;
    std::set<uint64_t> common;
    std::map<uint64_t, uint64_t> frames;
    constexpr uint8_t zr[] = {1, 'z', 'R', 0, 1, 0x78, 16, 1, 0x1b};
    for (size_t n = 0; pos + 4 <= data.size() && n <= 2ull * count; ++n) {
        auto size = word(pos);
        if (!size) break;
        if (size < 4 || size > data.size() - pos - 4) return unsupported;
        auto back = word(pos + 4);
        if (!back) {
            if (size >= 4 + sizeof(zr) && !std::memcmp(data.data() + pos + 8, zr, sizeof(zr)))
                common.insert(pos);
        } else if (size >= 13 && common.contains(pos + 4 - back) && !data[pos + 16]) {
            auto pc = load->vaddr + pos + 8 + int32_t(word(pos + 8));
            auto length = word(pos + 12);
            if (pc >= start && pc - start < rx.bytes.size() && length &&
                length <= rx.bytes.size() - (pc - start))
                frames.emplace(pos, pc);
        }
        pos += 4ull + size;
    }
    auto target = [&](size_t i) { return h.vaddr + int32_t(word(header + 12 + 8*i)); };
    for (size_t i = 1; i < count; ++i)
        if (target(i) <= target(i-1)) return unsupported;
    for (size_t i = 0; i < count; ++i) {
        auto frame = frames.find(header + int32_t(word(header + 16 + 8*i)));
        if (frame != frames.end() && frame->second == target(i))
            add(text.image.bias + frame->second, "unwind");
    }
    return "unwind-index";
}
}
