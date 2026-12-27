#pragma once

#include "ps5/cpu.hpp"
#include "ps5/loader.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <stdexcept>
#include <vector>

namespace ps5::runtime {
struct NativeTls {
    static constexpr uint64_t page = 4096;
    uint64_t block, pages; // Aligned TLS bytes and page-rounded bytes below FS.
};

// AnyPS5 7251c7a8, core/relinker/elfpatcher/src/macos/MacOsImage.cpp
// GuestTlsBlockSize and MacOsGuestModuleWriter.cpp (TPOFF64). Main TLS
// ends at FS, followed by a self pointer even when PT_TLS is absent.
inline NativeTls native_tls_layout(const loader::Mapping& image, uint64_t fs) {
    constexpr uint64_t limit = 1ull << 47, page = NativeTls::page;
    if (!fs || fs % page || fs > limit - page)
        throw std::runtime_error("native_tls_address");
    const auto& t = image.module.tls;
    if (!t) return {};
    const auto align = std::max<uint64_t>(1, t->align);
    if (!std::has_single_bit(align) || align > 8192 || fs % align ||
        t->memsz > (1u << 20) || t->filesz > t->memsz || image.bias >= limit ||
        t->vaddr > limit - image.bias || t->memsz > limit - image.bias - t->vaddr)
        throw std::runtime_error("invalid_scoped_tls");
    if (t->filesz && std::ranges::none_of(image.module.segments, [&](const auto& s) {
            return (s.flags & 4) && t->vaddr >= s.vaddr && t->filesz <= s.filesz &&
                   t->vaddr - s.vaddr <= s.filesz - t->filesz &&
                   t->offset >= s.offset && t->offset - s.offset == t->vaddr - s.vaddr;
        }))
        throw std::runtime_error("invalid_scoped_tls_template");
    const auto block = (t->memsz + align - 1) & ~(align - 1);
    const auto pages = (block + page - 1) & ~(page - 1);
    if (fs <= pages) throw std::runtime_error("native_tls_address");
    return {block, pages};
}

// Use the layout reserved for this image and FS. Read tdata from the
// relocated mapping, leaving tbss and padding zero in the fresh pages.
inline uint64_t install_native_tls(cpu::Engine& engine, const loader::Mapping& image,
                                   uint64_t fs, NativeTls layout) {
    engine.map(fs - layout.pages, layout.pages + NativeTls::page, 6);
    if (const auto& t = image.module.tls; t && t->filesz) {
        std::vector<uint8_t> data(t->filesz);
        engine.read(image.bias + t->vaddr, data);
        engine.write(fs - layout.block, data);
    }
    const auto self = std::bit_cast<std::array<uint8_t, 8>>(fs);
    if (engine.memory().write(fs, self) != cpu::CopyResult::ok)
        throw std::runtime_error("native_write_denied");
    return fs;
}
}
