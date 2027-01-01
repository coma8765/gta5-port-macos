#pragma once
#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"

namespace archive_graphics {
inline void check_pixel_coverage() {
    using Words = std::vector<uint32_t>;
    auto lower = [](const Words& words) {
        return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(words)).source;
    };
    auto check = [](bool ok) {
        if (!ok) throw std::runtime_error("incorrect pixel coverage");
    };
    auto failure = [&](const Words& words, std::string_view reason) {
        try { lower(words); }
        catch (const std::runtime_error& error) {
            check(std::string_view(error.what()).contains(reason));
            return;
        }
        throw std::runtime_error("accepted ambiguous pixel coverage");
    };

    auto reject = [&](Words words, unsigned index, uint32_t replacement) {
        words.at(index) = replacement;
        failure(words,"");
    };

    constexpr uint32_t save = 0xbe98047e, quad = 0xbefe0a7e, restore = 0xbefe0418;
    constexpr uint32_t gt_x = 0x7c080480, lt_y = 0x7c020680, filter = 0x8a986a18;
    constexpr uint32_t zero = 0x7e000280, color = 0xf800180f, end = 0xbf810000;
    constexpr uint32_t clear = 0xbefe0480, disabled = 0xf8001c00;
    // Leave WQM directly. A packed zero still needs a format.
    const Words direct{save,quad,gt_x,filter,0xbf840005,restore,zero,color,0,end,clear,disabled,0,end};
    check(lower(direct).contains("if (!p12) discard_fragment();"));
    reject(direct,5,0xbefe0416);
    reject(direct,7,0xf8001c0f);
    reject(direct,11,0xf8001880);
    reject(direct,11,color);
    const Words image{save,quad,0x7e080281,0x7e0a0281,0xf0000a08,4,0xbf8c3f70,
                      0x7c080080,filter,0xbf840005,restore,zero,color,0,end,clear,disabled,0,end};
    check(lower(image).contains("if (!p32) discard_fragment();"));
    reject(image,6,0xbf8c3f71);

    // The second compare executes only for lanes surviving the first.
    const Words twice{gt_x,0x8a986a7e,0xbf84000a,restore,zero,lt_y,filter,0xbf840005,
                      restore,zero,color,0,end,clear,disabled,0,end};
    const auto combined = lower(twice);
    check(combined.contains("p24 = p4 && !(p20);") && combined.contains("if (!p24) discard_fragment();"));
    for (auto clobber : {0xbe980380u,0xbe990380u}) reject(twice,4,clobber);
    for (auto clobber : {0xbeea0380u,0xbeeb0380u}) reject(twice,5,clobber);
    reject(twice,4,0xbf820001); // bypass the reaching compare
    reject(twice,7,0xbf840004);
    reject(twice,8,0xbefe041a);
    Words read = twice;
    read.insert(read.begin()+9,{0xf424000e,0xfa000000,0xbf8cc07f});
    read[2] += 3;
    read[7] += 3;
    failure(read,"unproven pixel scalar read path at byte 36");
    reject(twice,9,0xbf860000); // no VCC vote after narrowing

    // EXECZ skips directly to the inner restore. Neither the skipped
    // wave nor inactive lanes of a mixed wave lose their coverage.
    const Words arm{save,quad,gt_x,0xbe94246a,0xbf880003,lt_y,filter,0xbf840006,
                    0xbefe0414,restore,zero,color,0,end,clear,disabled,0,end};
    check(lower(arm).contains("p24 = !(p8 && p20);"));
    Words exact = arm;
    exact.erase(exact.begin()+1);
    check(lower(exact).contains("p20 = !(p4 && p16);"));
    reject(arm,4,0xbf880004);
    reject(arm,8,restore);
    reject(arm,9,0xbefe0414);
    reject(arm,5,zero); // pre-arm VCC is stale
    reject(arm,3,0xbe942480); // skipped filter cannot authorize a second terminal block

    const Words depth{save,quad,gt_x,filter,0xbf840008,0xbefe0a18,restore,zero,
                      0xf8001081,0,0xf800080f,0,end,clear,0xf8001880,0,end};
    const auto source = lower(depth);
    check(source.contains("out.depth =") && source.find("discard_fragment") < source.find("out.depth ="));
    reject(depth,8,color);
    reject(depth,14,0xf8001881);
}
}
