#pragma once

#include "loader/native_tls.hpp"
#include "ps5/cpu.hpp"

#include <array>

namespace ps5::runtime {
using loader::NativeTls;
using loader::main_thread_fs;
using loader::native_tls_layout;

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
