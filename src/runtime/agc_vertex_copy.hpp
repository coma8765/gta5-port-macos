#pragma once
#include "runtime/agc_compute_guard.hpp"
#include "runtime/native_startup.hpp"

namespace ps5::runtime {
inline bool valid_vertex_copy(cpu::Engine& engine, const cpu::Registers& r, const PlatformCall& site,
                              const NestedSurface& surface, uint64_t dcb, uint64_t base) {
    constexpr uint64_t size = 4 * 1024 * 1024, tail = 3 * 4096 + 512;
    const auto sp = site.rsp, vertices = site.options;
    if (!site.callers || !sp || sp > UINT64_MAX - 232 || r.rsp != sp ||
        r.rsi != site.source || r.rdi != site.output || site.length != 32 || r.rdx != site.length ||
        !vertices || vertices > (1ull << 48) - 192 || !engine.gpu_readable(vertices, 192) ||
        dcb < 36 || r.rsi != dcb - 36 || !valid_command_buffer(engine, dcb, base, 0) ||
        r.rdi != base + size - tail) return false;

    auto word = [&](uint64_t address) {
        std::array<uint8_t, 8> bytes{};
        if (engine.memory().read(address, bytes) != cpu::CopyResult::ok) return uint64_t{};
        return std::bit_cast<uint64_t>(bytes);
    };
    if (!surface.storage || !surface.target || !surface.parent_resume ||
        !site.return_pc || word(sp) != site.return_pc || !site.callers->matches(r, word) ||
        word(sp + 56) != surface.storage || word(sp + 64) != dcb || word(sp + 72) != sp + 120 ||
        word(sp + 96) != surface.target || word(sp + 104) != surface.storage ||
        word(sp + 120) != sp + 232 || word(sp + 128) != surface.parent_resume ||
        word(dcb + 24) != r.rdi) return false;

    // The two interleaved views address the first and second halves
    // of each of six 32-byte records. Preserve the format words verbatim.
    for (uint64_t offset : {0u, 16u}) {
        const auto address = word(r.rsi + offset);
        if ((address & 0xffffffffffffull) != vertices + offset ||
            ((address >> 48) & 0x3fff) != 32 || uint32_t(word(r.rsi + offset + 8)) != 6)
            return false;
    }
    return true;
}

using VertexDescriptors = std::array<uint8_t, 32>;

// The copy helper has returned. Its outer frames still own the target
// and both views must match the descriptor bytes staged for this draw.
inline bool valid_vertex_config(cpu::Engine& engine, uint64_t sp, uint64_t id, uint64_t dst,
                                bool copied, const PlatformCall& upload, const NestedSurface& surface,
                                uint64_t dcb, uint64_t base, const VertexDescriptors& staged, bool drawing = false) {
    constexpr uint64_t tail = 4 * 1024 * 1024 - 3 * 4096;
    if (!sp || sp > UINT64_MAX - 0x128 || sp + 64 != upload.rsp || !id ||
        !upload.callers || !upload.callers->parent_resume || !surface.storage || !surface.target ||
        !surface.parent_resume || !valid_command_buffer(engine, dcb, base, 0) ||
        dst < base + tail || dst > base + tail + 4096 - 8 || (dst & 7) ||
        upload.output != base + tail - 512 || upload.source != dcb - 36) return false;
    auto& memory = engine.memory();
    auto word = [&](uint64_t address) -> std::optional<uint64_t> {
        std::array<uint8_t, 8> bytes{};
        if (memory.read(address, bytes) != cpu::CopyResult::ok) return {};
        return std::bit_cast<uint64_t>(bytes);
    };
    if (word(dcb + 24) != upload.output || word(sp + 0x78) != surface.storage ||
        word(sp + 0x80) != dcb || word(sp + 0x88) != sp + 0xb8 ||
        word(sp + 0x90) != upload.callers->parent_resume || word(sp + 0xa0) != surface.target ||
        word(sp + 0xa8) != surface.storage || word(sp + 0xb8) != sp + 0x128 ||
        word(sp + 0xc0) != surface.parent_resume) return false;
    VertexDescriptors current{};
    for (auto address : {upload.source, upload.output})
        if (memory.read(address, current) != cpu::CopyResult::ok || current != staged) return false;

    // The wrapper supplies one template register with a zero value.
    std::array<uint8_t, 4> reg{};
    if (memory.read(id, reg) != cpu::CopyResult::ok) return false;
    const uint64_t pair = std::bit_cast<uint32_t>(reg);
    // The draw CALL reuses the old source slot for its return PC. The
    // committed table entry remains live and must still match the template.
    return pair && (drawing || word(sp + 0x50) == pair) && (!(copied || drawing) || word(dst) == pair);
}
}
