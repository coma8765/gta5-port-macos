#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>

namespace ps5::runtime::live_profile {
// Symbolically follow GFX10 wave64 dataflow up to END_PROGRAM. The only
// control split skips the entire body when the intersection of the three
// bounds masks is empty. Bytes after END_PROGRAM are unreachable metadata.
inline bool scoped_copy_is_array(std::span<const uint8_t> code, unsigned vgprs) {
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_scoped_copy_shader");
    };
    using Word = uint32_t;
    size_t pc = 0;
    require(code.size() % 4 == 0 && vgprs >= 4 && vgprs <= 256);
    auto next = [&] {
        require(pc < code.size()/4 && pc < 256);
        Word w;
        std::memcpy(&w, code.data() + 4*pc++, 4);
        return w;
    };

    enum Value {
        unknown, local_x, local_y, group_x, group_y, group_z, x, y,
        width, height, depth, origin_x, origin_y, layer, input_x, input_y,
        src_x, src_y, dst_x, dst_y, dst_z, red, green, blue, alpha, descriptor_lo, descriptor_hi
    };
    std::array<Value,256> v{local_x,local_y};
    std::array<Value,108> s{};
    s[14] = group_x;
    s[15] = group_y;
    s[16] = group_z;
    constexpr unsigned vcc = 106;
    // Bits 0..2 represent X,Y,Z comparisons, respectively. Scalar loads
    // overwrite complete aligned pairs and invalidate previous predicates.
    std::array<unsigned,54> masks{};
    auto mask = [&](unsigned reg) -> unsigned& {
        require(!(reg & 1) && ((reg >= 14 && reg < 104) || reg == vcc));
        return masks[reg/2];
    };
    auto set_mask = [&](unsigned reg, unsigned bits) {
        mask(reg) = bits;
        s[reg] = s[reg+1] = unknown;
    };
    bool scalar_pending = false, image_pending = false, z_test = false;
    bool masked = false, loaded = false, stored = false, array = false;
    size_t exit = 0;
    for (;;) {
        const auto w = next();
        if (w == 0xbf810000) {
            require(stored && pc-1 == exit);
            return array;
        }
        if ((w & ~63u) == 0xbfa00000 || (w >> 16) == 0xbf80) continue; // prefetch, nop
        if (w == 0xbf8cc07f || w == 0xbf8c0070 || w == 0xbf8c0000) {
            scalar_pending = false;
            if (w != 0xbf8cc07f) image_pending = false;
            continue;
        }
        require(!stored && (!loaded || w == 0xf0200f08 || w == 0xf0200f28));
        const unsigned a = w & 255, b = (w >> 8) & 255, d = (w >> 16) & 127;
        const unsigned va = (w >> 9) & 255, vd = (w >> 17) & 255;
        const auto smem = w & ~(127u << 6);
        if (smem == 0xf4280004 || smem == 0xf42c0004 || smem == 0xf40c0006) {
            // S_BUFFER_LOAD from the user buffer or S_LOAD through s[12:13].
            const bool extent = smem == 0xf4280004, target = smem == 0xf40c0006;
            const unsigned first = (w >> 6) & 127, count = extent ? 4 : 8;
            require(!scalar_pending && !(first % 4) && first >= 16 && first+count <= 104 &&
                    next() == (extent ? 0xfa000020 : 0xfa000000));
            constexpr Value origins[]{origin_x,origin_y,layer,unknown,input_x,input_y,unknown,unknown};
            constexpr Value sizes[]{width,height,depth,unknown};
            for (unsigned j = 0; j < count; ++j) {
                masks[(first+j)/2] = 0;
                s[first+j] = target ? (j < 4 ? descriptor_lo : descriptor_hi)
                                      : extent ? sizes[j] : origins[j];
            }
            scalar_pending = true;
        } else if ((w >> 8) == 0xd74600) { // V_LSHL_ADD_U32
            const auto args = next();
            const unsigned group = args & 511, lane = (args >> 18) & 255;
            require(!scalar_pending && a < vgprs && lane < vgprs && group < 104 &&
                    args == (group | (131u << 9) | ((256u+lane) << 18)));
            if (s[group] == group_x && v[lane] == local_x) v[a] = x;
            else {
                require(s[group] == group_y && v[lane] == local_y);
                v[a] = y;
            }
        } else if ((w >> 16) == 0xbf0a) { // S_CMP_LT_U32
            require(!scalar_pending && a < 104 && b < 104 && s[a] == group_z && s[b] == depth);
            z_test = true;
        } else if ((w & 0xfffe0000) == 0x7d880000) { // V_CMP_GT_U32, DWORD SDWA or VCC
            require(!scalar_pending && va < vgprs && !(w & 256));
            unsigned reg = vcc, size = a;
            if (a == 249) {
                const auto ext = next();
                require((ext & 0xffff8080) == 0x06868000);
                reg = (ext >> 8) & 127;
                size = ext & 127;
            }
            require(size < 104);
            if (s[size] == width && v[va] == x) set_mask(reg, 1);
            else {
                require(s[size] == height && v[va] == y);
                set_mask(reg, 2);
            }
        } else if ((w & 0xff80ffff) == 0x8580807e) { // S_CSELECT_B64 EXEC, 0
            require(z_test && !masked && !scalar_pending);
            set_mask(d, 4);
        } else if ((w & 0xff800000) == 0x87800000) { // S_AND_B64
            require(!scalar_pending && mask(a) && mask(b));
            set_mask(d, mask(a) | mask(b));
            z_test = false; // SCC overwritten
        } else if ((w & 0xff80ff00) == 0xbe802400) { // S_AND_SAVEEXEC_B64
            require(!masked && !scalar_pending && mask(a) == 7);
            set_mask(d, 0);
            masked = true;
        } else if ((w >> 16) == 0xbf88) { // S_CBRANCH_EXECZ
            require(masked && !exit && !(w & 0x8000));
            exit = pc + (w & 65535);
        } else if ((w & 0xfe000100) == 0x4a000000) { // V_ADD_NC_U32
            require(!scalar_pending && exit && vd < vgprs);
            if (a == 249) {
                const auto ext = next();
                require((ext & 0xffffff80) == 0x86860600 && (ext & 127) < 104 && va < 104 &&
                        s[ext & 127] == group_z && s[va] == layer);
                v[vd] = dst_z;
            } else {
                require(a < 104 && va < vgprs);
                if (s[a] == input_x && v[va] == x) v[vd] = src_x;
                else if (s[a] == input_y && v[va] == y) v[vd] = src_y;
                else if (s[a] == origin_x && v[va] == x) v[vd] = dst_x;
                else {
                    require(s[a] == origin_y && v[va] == y);
                    v[vd] = dst_y;
                }
            }
        } else if (w == 0xf0000f08 || w == 0xf0200f08 || w == 0xf0200f28) {
            const auto args = next();
            const unsigned addr = args & 255, data = (args >> 8) & 255, resource = (args >> 16)*4;
            require(exit && addr+1 < vgprs && data+4 <= vgprs);
            if (w == 0xf0000f08) {
                require(!loaded && !resource && v[addr] == src_x && v[addr+1] == src_y);
                v[data] = red;
                v[data+1] = green;
                v[data+2] = blue;
                v[data+3] = alpha;
                loaded = image_pending = true;
            } else {
                array = w == 0xf0200f28;
                require(loaded && !image_pending && !scalar_pending && resource <= 96 &&
                        v[addr] == dst_x && v[addr+1] == dst_y &&
                        (!array || (addr+2 < vgprs && v[addr+2] == dst_z)) &&
                        v[data] == red && v[data+1] == green && v[data+2] == blue && v[data+3] == alpha);
                for (unsigned j = 0; j < 8; ++j)
                    require(s[resource+j] == (j < 4 ? descriptor_lo : descriptor_hi));
                stored = true;
            }
        } else require(false);
    }
}
}
