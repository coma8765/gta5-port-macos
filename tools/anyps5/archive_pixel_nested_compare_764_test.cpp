#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

namespace {
using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;
void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("nested comparison mismatch at line " + std::to_string(at.line()));
}
auto lower(const Code& code, PixelRequest request = {}) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),request);
}
void reject(const Code& code, unsigned pc) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view msg(e.what());
        const auto where = "at byte " + std::to_string(pc);
        if (msg.ends_with(where) || msg.contains(where + " ")) return;
        throw;
    }
    throw std::runtime_error("accepted unsafe comparison at " + std::to_string(pc));
}
}

int main() {
    constexpr Word wait = 0xbf8cc07f;
    // The first mask bypasses the quad. The next bypasses the literal
    // and CMPX. The last bypasses only the final update to v0.
    const Code code{
        0xf4200a04,0xfa000000,wait,0x7e000280,0x7e0202f2,
        0x7d840480,0xbea2246a,0xbf880013,
        0x7c020300,0xf4280004,0xfa000020,
        0x020000ff,0x3f800000,wait,
        0x7e000200,0x7e080201,0xbe90046a,0xbeea2410,0xbf880007,
        0x7e000202,0xbe8303ff,0xbf000000,0x7e020304,
        0x7c220803,0xbf880001,0x7e000301,
        0xbefe046a,0xbefe0422,0xf4280004,0xfa000040,wait,
        0xf800180f,0x01000100,0xbf810000};
    const auto stage = lower(code);
    const auto& text = stage.source;
    check(stage.reads.size() == 2 && stage.reads[1].slot == 8 && stage.reads[1].offset == 64);
    check(text.contains("r60 = p36_1;") &&
          text.contains("p92 = ((p20) && (p32)) && (rdna_compare(3204448256u, r60, 1u));") &&
          text.contains("join104_0_92 = p92 ? r100 : r76;") &&
          text.contains("join104_0_68 = p32 ? join104_0_92 : r56;") &&
          text.contains("join108_0 = p20 ? join104_0_68 : r12;"));

    auto change = [&](unsigned index, Word value) {
        auto copy = code;
        copy[index] = value;
        return copy;
    };
    for (Word bits : {0u,0x80000000u,1u,0x80000001u,0x7f800000u,0x7fc00001u}) {
        const auto source = lower(change(21,bits)).source;
        check(source.contains("rdna_compare(" + std::to_string(bits) + "u, r60, 1u)"));
    }
    for (unsigned mode : {0u,16u,32u,48u}) {
        PixelRequest request;
        request.float_mode = mode;
        const auto source = lower(change(21,1),request).source;
        for (std::string x : {"1u","r60"})
            check(source.contains("(" + x + " & 0x7fffffffu) < 0x00800000u") == !(mode & 16));
    }

    reject(change(13,wait|256),36); // pending quad
    reject(change(20,0xbe8203ff),92); // s3 still holds the quad word
    reject(change(23,0x7c220802),92); // different scalar source
    reject(change(23,0x7c221003),92); // undefined VGPR
    reject(change(24,0xbf860001),92); // VCCZ
    reject(change(24,0xbf880002),92); // skips VCC restore
    reject(change(25,0xbeea0380),92); // clobbered saved mask
    reject(change(25,0x7c020300),92); // new VCC vote
    reject(change(26,0xbefe0422),72); // wrong restore
    reject(change(28,0xf4280006),36); // different descriptor
    reject(change(29,0xfa00001c),36); // prefix four bytes short
    auto pending = code;
    pending.insert(pending.begin()+23,{0xf4200b04,0xfa000000});
    pending[7] += 2;
    pending[18] += 2;
    reject(pending,92);
    auto escape = code;
    escape.insert(escape.begin()+27,0x7e000203); // s3 is private to the saved mask
    ++escape[7];
    reject(escape,108);
    // A second EXECZ can skip the reload even when its descriptor,
    // offset and destination all match. It cannot own the private quad.
    auto divergent = code;
    divergent.insert(divergent.begin()+31,0xbefe0422);
    divergent.insert(divergent.begin()+28,{0x7d840480,0xbea2246a,0xbf880003});
    reject(divergent,36);

    // After the nested restore the outer arm is still conditional.
    // Its mandatory reload covers [0,80), excluding the next DWORD.
    auto uncovered = code;
    uncovered.insert(uncovered.begin()+27,{0xf4201a84,0xfa000050,wait,0x7e00026a});
    uncovered[7] += 4;
    reject(uncovered,108);

    auto stale = code;
    stale.insert(stale.begin()+27,0xbe880380);
    ++stale[7];
    reject(stale,116);
}
