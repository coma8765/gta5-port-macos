#pragma once

#include "ps5/cpu.hpp"
#include "ps5/loader.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <span>
#include <stdexcept>
#include <vector>

namespace ps5::runtime {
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

// Freeze relocated tdata before guest code or checkpoint restoration can
// change it. Every thread starts with the same zeroed tbss and padding.
class NativeTlsTemplate {
    std::vector<uint8_t> initial;

public:
    const NativeTls layout;

    NativeTlsTemplate(cpu::Engine& engine, std::span<const loader::Mapping> images, uint64_t fs,
                      const NativeTls* expected = nullptr)
        : layout(native_tls_layout(images, fs)) {
        if (expected && layout != *expected) throw std::runtime_error("native_tls_layout_mismatch");
        initial.resize(layout.block);
        for (size_t i = 0; i < images.size(); ++i) {
            const auto& t = images[i].module.tls;
            if (!t || !t->filesz) continue;
            auto bytes = std::span(initial).subspan(layout.block - layout.slots[i].distance, t->filesz);
            if (engine.memory().read(images[i].bias + t->vaddr, bytes) != cpu::CopyResult::ok)
                throw std::runtime_error("invalid_scoped_tls_template");
        }
    }

    uint64_t install(cpu::Engine& engine, uint64_t fs) const {
        layout.check_fs(fs);
        engine.map(fs - layout.pages, layout.pages + NativeTls::page, 6);
        if (!initial.empty()) engine.write(fs - layout.block, initial);
        const auto self = std::bit_cast<std::array<uint8_t, 8>>(fs);
        if (engine.memory().write(fs, self) != cpu::CopyResult::ok)
            throw std::runtime_error("native_write_denied");
        return fs;
    }
};

inline uint64_t install_native_tls(cpu::Engine& engine, std::span<const loader::Mapping> images,
                                   uint64_t fs, const NativeTls& layout) {
    return NativeTlsTemplate(engine, images, fs, &layout).install(engine, fs);
}

inline uint64_t install_native_tls(cpu::Engine& engine, const loader::Mapping& image,
                                   uint64_t fs, const NativeTls& layout) {
    return install_native_tls(engine, {&image, 1}, fs, layout);
}
}
