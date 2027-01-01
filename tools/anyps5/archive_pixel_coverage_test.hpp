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
    auto failure = [&](const Words& words, std::string_view reason, const PixelRequest& request = {}) {
        try { pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(words),request); }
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

    // Two adjacent raw descriptors share a pointer, but each owns only
    // its 32 bytes. A varying comparison can leave EXEC empty or mixed,
    // including when WQM has added helper lanes.
    using namespace ps5::gpu;
    constexpr Word wait = 0xbf8cc07f;
    const Words adjacent{
        0xf40c0800,0xfa000000,wait,zero, // s32:39, default export
        save,quad,gt_x,0xbe94246a,0xbf880004,
        0xf40c0a00,0xfa000020,wait,0x7e00022f, // s40:47, consume last word
        0xbefe0414,restore,color,0,end};
    auto stage = [](const Words& code) {
        return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
    };
    failure(adjacent,"unproven pixel scalar read path at byte 36");
    // Mask a varying input to four bits and exclude 7 and 0. Neither
    // comparison supplies a whole-wave vote, even with a drained queue.
    auto masked = adjacent;
    masked.erase(masked.begin()+6);
    masked.insert(masked.begin()+6,{0x3602048f,0x7d8a02f9,0x0686a087,
                                    0x7d8a0280,0x87ea206a});
    failure(masked,"unproven pixel scalar read path at byte 52");
    auto exact_wave = adjacent;
    exact_wave.erase(exact_wave.begin()+4,exact_wave.begin()+6);
    exact_wave.erase(exact_wave.begin()+12);
    failure(exact_wave,"unproven pixel scalar read path at byte 28");

    auto known = adjacent;
    known[7] = 0xbe942480; // EXEC &= 0, branch skips the second load and wait
    const auto off = stage(known);
    check(off.reads.size() == 1 && off.reads[0].raw && off.reads[0].bytes == 32 &&
          off.reads[0].offset == 0);
    const Word users[]{0x1000,0}, moved[]{0x2000,0};
    const std::array<uint8_t,64> data{};
    const Snapshot first[]{{0x1000,std::span(data).first(32)}};
    check(archive_graphics::bind(off.reads,users,first).size() == 1);

    known[7] = 0xbe94247e; // EXEC &= EXEC
    const auto on = stage(known);
    check(on.reads.size() == 2 && on.reads[1].raw && on.reads[1].offset == 32 &&
          on.reads[1].bytes == 32 && on.reads[0].slot != on.reads[1].slot);
    const Snapshot full[]{{0x1000,data}}, relocated[]{{0x2000,data}};
    const auto bound = archive_graphics::bind(on.reads,users,full);
    check(bound.size() == 2 && bound.back().data.data() == data.data()+32);
    auto invalid = [&](std::span<const Word> bank, std::span<const Snapshot> memory,
                       std::string_view reason) {
        try { archive_graphics::bind(on.reads,bank,memory); }
        catch (const Error& e) { check(e.reason == reason); return; }
        throw std::runtime_error("accepted invalid guarded descriptor range");
    };
    const Snapshot short_view[]{{0x1000,std::span(data).first(63)}};
    const Snapshot conflict[]{full[0],{0x103c,std::span(data).last(4)}};
    invalid(users,short_view,"missing_range");
    invalid(users,conflict,"overlapping_snapshot");
    invalid(moved,full,"missing_range");
    check(archive_graphics::bind(on.reads,moved,relocated).size() == 2);
    // A previous active translation and a complete table cannot prove
    // the next wave active. Even a higher raw offset owns no prefix.
    PixelRequest request;
    request.users = {0x1000,0};
    request.memory = full;
    failure(masked,"unproven pixel scalar read path at byte 52",request);
    auto higher = adjacent;
    higher[1] = 0xfa000040;
    failure(higher,"unproven pixel scalar read path at byte 36");
    reject(known,11,wait | 0x100); // last word still pending
    reject(known,13,restore); // wrong inner join
    auto stale = adjacent;
    stale.insert(stale.begin()+7,0xbe810380); // changed high pointer word
    failure(stale,"unproven pixel scalar read path at byte 40");
}
}
