#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"

using namespace archive_graphics;
using namespace ShaderRecompiler;

static void check(bool condition) {
    if (!condition) throw std::runtime_error("pixel translation mismatch");
}

static void reject(std::span<const uint32_t> code, unsigned mode) {
    try {
        pixel_msl(RdnaInstructionDecoder{}.Decode(code),mode);
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error("accepted unsupported pixel program");
}

int main() {
    // Generated GFX10 v_mov_b32 v3, literal, v_bfrev_b32 v4, 5.
    uint32_t packed[]{0x7e0602ff,0x40003800,0x7e087085,0xf8001c0f,0x403,0xbf810000};
    auto p = pixel_msl(RdnaInstructionDecoder{}.Decode(packed),4);
    check(p.reads.empty() && p.source.contains("reverse_bits(5u)") &&
          p.source.contains("as_type<half2>(r8)"));
    reject(packed,9);
    packed[4] = 0x503; // undefined register
    reject(packed,4);
    packed[4] = 0x403;
    packed[3] ^= 1;
    reject(packed,4);

    uint32_t direct[]{0x7e0602f2,0xf800180f,0x03030303,0xbf810000};
    p = pixel_msl(RdnaInstructionDecoder{}.Decode(direct),9);
    check(p.reads.empty() && p.source.contains("uint4(r0, r0, r0, r0)"));
    reject(direct,4);

    uint32_t hint[]{0xbfa00001,0x7e0602f2,0xf800180f,0x03030303,0xbf810000};
    for (unsigned n = 1; n <= 3; ++n) {
        hint[0] = 0xbfa00000 | n;
        p = pixel_msl(RdnaInstructionDecoder{}.Decode(hint),9);
        check(p.source.contains("uint4(r4, r4, r4, r4)"));
    }
    hint[0] |= 0x8000;
    reject(hint,9);
    hint[0] = 0xbfa00003;
    hint[1] = 0x7e060107; // unsupported VOP1 after a valid prefetch
    try {
        pixel_msl(RdnaInstructionDecoder{}.Decode(hint),9);
        check(false);
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()).contains("byte 4 (RDNA op "));
    }

    // s_buffer_load_dwordx4 s[4:7], s[0:3], 16 followed by two PKRTZ.
    uint32_t loads[]{0xf4280100,0xfa000010,0xbf8cc07f,0xd52f0002,0xa04,
                     0xd52f0003,0xe06,0xf8001c0f,0x302,0xbf810000};
    p = pixel_msl(RdnaInstructionDecoder{}.Decode(loads),4);
    check(p.reads.size() == 1 && p.reads[0].sgpr == 0 && p.reads[0].offset == 16 &&
          p.reads[0].bytes == 16 && p.source.contains("pack_rtz(b0[7])"));
    loads[2] |= 0x100; // lgkmcnt(1) leaves the load pending
    reject(loads,4);
    loads[2] ^= 0x100;
    loads[0] |= 0x20000; // reserved SMEM encoding bit
    reject(loads,4);
    loads[0] ^= 0x20000;
    loads[3] |= 0x8000; // clamp
    reject(loads,4);
}
