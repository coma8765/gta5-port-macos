#pragma once

#include "gpu/scalar_views.hpp"
#include "gpu/submission.hpp"
#include <algorithm>
#include <array>
#include <optional>
#include <span>
#include <stdexcept>

namespace ps5::runtime::live_profile {
inline constexpr size_t scoped_extra_words = 52;
enum class ScopedExtraKernel { unknown, buffer_x, image_x, volume, buffer_xyzw };

// A bounded straight-line recognizer plus one forward branch to S_ENDPGM.
// GFX1010 operand fields from llvm-mc --show-encoding -mcpu=gfx1010.
// No guest allocation metadata, addresses or payloads enter the recognition.
inline ScopedExtraKernel decode_scoped_extra(std::span<const uint32_t> code) {
    using K = ScopedExtraKernel;
    using W = uint32_t;
    constexpr W vcc = 106, exec = 126, zero = 128, sdwa = 249;
    size_t pc = 0;
    auto word = [&](W value) { return pc < code.size() && code[pc++] == value; };
    auto vg = [](W i) { return 256u + i; };
    auto vop3 = [&](W op, W dst, W a, W b, W c = 0) {
        return word((op << 16) | dst) && word(a | (b << 9) | (c << 18));
    };
    auto coord = [&](W dst, W group, W shift, W local) {
        return vop3(0xd746, dst, group, zero + shift, vg(local));
    };
    auto load = [&](W width_log2, W dst, W desc, W offset) {
        return word(0xf4200000u | (width_log2 << 18) | (dst << 6) | (desc / 2)) &&
               word((125u << 25) | offset);
    };
    auto move = [&](W dst, W src) { return word(0x7e000200u | (dst << 17) | src); };
    auto lgkm = [&] { return word(0xbf8cc07fu); };
    auto image = [&](W dim, W mask, W coord_base, W data) {
        return word(0xf0200000u | (mask << 8) | (dim << 3)) &&
               word(coord_base | (data << 8));
    };
    auto end = [&] { return word(0xbf810000u); };
    // Single scalar, broadcast into indexed FORMAT_X or a 2D array.
    if (coord(0, 8, 6, 0) && load(0, vcc, 4, 0) && lgkm() && move(1, vcc) &&
        word(0xe0102000u) && word((zero << 24) | (1u << 8)) && end()) return K::buffer_x;
    pc = 0;
    // Four consecutive scalar constants feed V0..3. V4 is the record index.
    if (coord(4, 8, 6, 0) && load(2, 12, 4, 0) && lgkm() &&
        move(0, 12) && move(1, 13) && move(2, 14) && move(3, 15) &&
        word(0xe01c2000u) && word((zero << 24) | 4u) && end()) return K::buffer_xyzw;
    pc = 0;
    if (coord(0, 12, 3, 0) && load(0, vcc, 8, 0) && lgkm() && move(3, vcc) &&
        coord(1, 13, 3, 1) && move(2, 14) && image(5, 1, 0, 3) && end()) return K::image_x;
    pc = 0;
    if (code.size() < scoped_extra_words) return K::unknown;
    auto sop2 = [&](W op, W dst, W a, W b) {
        return word((op << 23) | (dst << 16) | (b << 8) | a);
    };
    auto add = [&](W dst, W a, W b) { return word(0x4a000000u | (dst << 17) | (b << 9) | a); };
    // Group XYZ in s16:18. Mask lanes using XYZ bounds in s20:22.
    if (!(word(0xbfa00000u | 3) && coord(1, 17, 3, 1) && coord(3, 16, 3, 0) &&
          load(2, 20, 12, 32) && lgkm() &&
          word(0xbf0a0000u | (22 << 8) | 18) && word(0x7d880000u | (1 << 9) | 21) &&
          word(0x7d880000u | (3 << 9) | sdwa) && word(0x06868000u | (16 << 8) | 20) &&
          sop2(0x10b, 20, exec, zero) && sop2(0x10f, vcc, vcc, 20) &&
          sop2(0x10f, vcc, 16, vcc) && word(0xbe802400u | (vcc << 16) | vcc))) return K::unknown;
    const auto skip = W(scoped_extra_words - pc - 2);
    // V_MUL_LO_U32 has only two operands. LLVM emits inline zero in
    // unused SRC2. Accept a cleared field too, but no modifiers.
    auto multiply = [&](W dst, W a, W b) {
        if (!word(0xd5690000u | dst) || pc >= code.size()) return false;
        const auto operands = code[pc++];
        const auto src2 = operands >> 18;
        return (operands & 0x3ffffu) == (a | (b << 9)) && (!src2 || src2 == zero);
    };
    // Index = y * s106 + x * s107 + z * scalar[2]. Add output XYZ offsets.
    if (!(word(0xbf880000u | skip) && load(1, vcc, 12, 0) && lgkm() &&
          multiply(0, vcc, vg(1)) && multiply(2, vcc + 1, vg(3)) &&
          load(0, vcc, 12, 8) && lgkm() && sop2(0x126, vcc, vcc, 18) &&
          load(2, 20, 12, 16) && lgkm() && add(4, 20, 3) &&
          vop3(0xd76d, 0, vcc, vg(2), vg(0)) && add(5, 21, 1) &&
          add(6, sdwa, 22) && word(0x86860600u | 18))) return K::unknown;
    for (W i = 1; i < 4; ++i)
        if (!add(i, zero + i, 0)) return K::unknown;
    for (W i = 0; i < 4; ++i)
        if (!word(0xe0002000u) || !word((zero << 24) | (2 << 16) | (i << 8) | i)) return K::unknown;
    return word(0xbf8c3f70u) && image(2, 15, 4, 0) && end() && pc == scoped_extra_words
        ? K::volume : K::unknown;
}

// First unconditional read. The 3D shader guards the others with EXEC.
inline std::optional<gpu::BufferRange> scoped_extra_input(std::span<const uint32_t> code,
                                                         std::span<const uint32_t> user) {
    using K = ScopedExtraKernel;
    const auto k = decode_scoped_extra(code);
    if (k == K::unknown) return std::nullopt;
    const size_t base = k == K::volume ? 12 : k == K::image_x ? 8 : 4;
    if (user.size() < base + 4) throw gpu::Error{"missing_compute_user_data", 0};
    const gpu::Float4Buffer cb(user.subspan(base, 4), k == K::volume ? 3 : 1);
    if (k == K::volume) return gpu::BufferRange{cb.load_address<4>(32), 16};
    if (k == K::buffer_xyzw) return gpu::BufferRange{cb.load_address<4>(0), 16};
    return gpu::BufferRange{cb.load_address<1>(0), 4};
}


// The volume program fetches four consecutive byte records per active lane.
// Accept only a dense XYZ layout. This is the paused dependency set, not
// permission to reuse those bytes after an earlier dispatch has written them.
inline gpu::BufferRange scoped_volume_bytes(std::span<const uint32_t> descriptor,
                                            std::span<const uint32_t> strides,
                                            std::span<const uint32_t> extent) {
    auto require = [](bool valid) {
        if (!valid) throw std::runtime_error("invalid_scoped_volume_layout");
    };
    require(descriptor.size() == 4 && strides.size() == 3 && extent.size() == 3);
    const uint64_t address = descriptor[0] | (uint64_t(descriptor[1] & 65535) << 32);
    require(address && !(address & 3) && descriptor[1] >> 16 == 1 && descriptor[3] == 0x5004);
    uint64_t bytes = 4;
    for (auto axis : {0, 1, 2}) {
        const auto stride = axis == 0 ? strides[1] : axis == 1 ? strides[0] : strides[2];
        require(extent[axis] && stride == bytes && extent[axis] <= gpu::max_submission_bytes / bytes);
        bytes *= extent[axis];
    }
    require(bytes <= descriptor[2] && address <= (uint64_t{1} << 48) - bytes);
    return {address, size_t(bytes)};
}

}
