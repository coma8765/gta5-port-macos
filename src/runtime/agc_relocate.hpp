#pragma once
#include "runtime/agc_scratch.hpp"

namespace ps5::runtime {
// The guest copies the complete stack template before advancing its live
// cursor. Only inspect the two descriptors and the pinned caller arguments.
inline bool valid_scratch_copy(cpu::Engine& engine, const cpu::Registers& r, uint64_t dcb,
                               uint64_t command_base, uint64_t descriptor, bool surface = false) {
    constexpr uint64_t capacity = 4 * 1024 * 1024;
    constexpr uint64_t bytes = sizeof(scratch_words);
    static_assert(bytes == 148);
    using Buffer = std::array<uint64_t, 7>;
    if (!dcb || !command_base || descriptor < 0x50 || descriptor > UINT64_MAX - 0x438 ||
        dcb > UINT64_MAX - sizeof(Buffer) || command_base > UINT64_MAX - capacity ||
        ((descriptor | dcb) & 7) || r.rsp != descriptor - 0x50 || r.rdx != bytes ||
        r.rsi != descriptor + sizeof(Buffer) || engine.gpu_readable(descriptor, 1) ||
        engine.gpu_readable(r.rsi + 0x3ff, 1)) return false;
    auto read = [&]<typename T>(uint64_t address, T& value) {
        std::array<uint8_t, sizeof(value)> data{};
        if (engine.memory().read(address, data) != cpu::CopyResult::ok) return false;
        value = std::bit_cast<T>(data);
        return true;
    };
    std::array<uint64_t, 4> saved{};
    Buffer source{}, target{};
    std::array<uint32_t, scratch_words.size()> words{};
    if (!read(r.rsp + 8, saved) || saved != std::array{dcb, r.rsi + 60, r.rsi, r.rsi + 40} ||
        !read(descriptor, source) || source[0] != r.rsi || source[1] != r.rsi + 0x400 ||
        source[2] != r.rsi + bytes || source[3] != source[1] || !source[4] || source[5] || uint32_t(source[6]) ||
        !read(r.rsi, words) || words != scratch_template(surface) || !read(dcb, target)) return false;

    const auto [bottom, top, up, down, callback, user, reserved] = target;
    if (bottom != command_base || top != bottom + capacity || up != r.rdi ||
        ((bottom | up | down) & 3) || up < bottom || up > down || down > top ||
        top - down < 3 * 4096 || (down - up) / 4 < uint64_t{uint32_t(reserved)} + scratch_words.size() ||
        (up < dcb + sizeof(Buffer) && dcb < up + bytes)) return false;
    return engine.gpu_readable(bottom, capacity);
}
}
