#pragma once

#include "ps5/loader.hpp"

#include <algorithm>
#include <bit>
#include <span>
#include <stdexcept>
#include <vector>

namespace ps5::loader {
inline constexpr uint64_t main_thread_fs = 0x60000000;

struct NativeTls {
    static constexpr uint64_t page = 4096;
    struct Slot {
        uint64_t distance{}, size{}; // FS minus distance is the module's TLS base.
        bool operator==(const Slot&) const = default;
    };
    // One-based DTPMOD IDs follow Plan.modules, even for images without PT_TLS.
    std::vector<Slot> slots;
    uint64_t block{}, pages{}, alignment{page};
    bool operator==(const NativeTls&) const = default;

    void check_fs(uint64_t fs) const {
        if (fs <= pages || fs % alignment || fs > (1ull << 47) - page)
            throw std::runtime_error("native_tls_address");
    }

    uint64_t resolve(uint64_t fs, uint64_t module_id, uint64_t offset) const {
        check_fs(fs);
        if (!module_id || module_id > slots.size() || offset >= slots[module_id - 1].size)
            throw std::runtime_error("invalid_tls_index");
        return fs - slots[module_id - 1].distance + offset;
    }
};

// AnyPS5 7251c7a8, core/relinker/elfpatcher/src/macos/MacOsImage.cpp
// GuestTlsBlockSize and MacOsGuestModuleWriter.cpp (TPOFF64). Main TLS
// ends at FS. Pack dependencies below it without changing main offsets.
inline NativeTls native_tls_layout(std::span<const loader::Mapping> images, uint64_t fs) {
    constexpr uint64_t limit = 1ull << 47, capacity = 1u << 20, page = NativeTls::page;
    NativeTls layout;
    layout.check_fs(fs);
    for (const auto& image : images) {
        auto& slot = layout.slots.emplace_back();
        const auto& t = image.module.tls;
        if (!t) continue;
        const auto align = std::max<uint64_t>(1, t->align);
        if (!std::has_single_bit(align) || align > 8192 || fs % align ||
            t->memsz > capacity - layout.block || t->filesz > t->memsz || image.bias >= limit ||
            t->vaddr > limit - image.bias || t->memsz > limit - image.bias - t->vaddr)
            throw std::runtime_error("invalid_scoped_tls");
        if (t->filesz && std::ranges::none_of(image.module.segments, [&](const auto& s) {
                return (s.flags & 4) && t->vaddr >= s.vaddr && t->filesz <= s.filesz &&
                       t->vaddr - s.vaddr <= s.filesz - t->filesz &&
                       t->offset >= s.offset && t->offset - s.offset == t->vaddr - s.vaddr;
            }))
            throw std::runtime_error("invalid_scoped_tls_template");
        // Every permitted alignment divides capacity, so rounding up still fits.
        layout.block = (layout.block + t->memsz + align - 1) & ~(align - 1);
        layout.alignment = std::max(layout.alignment, align);
        slot = {layout.block, t->memsz};
    }
    layout.pages = (layout.block + page - 1) & ~(page - 1);
    layout.check_fs(fs);
    return layout;
}

inline NativeTls native_tls_layout(const loader::Mapping& image, uint64_t fs) {
    return native_tls_layout({&image, 1}, fs);
}

}
