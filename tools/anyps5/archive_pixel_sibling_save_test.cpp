#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using Code = std::vector<uint32_t>;

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("sibling save mismatch at line " + std::to_string(site.line()));
}

static void reject(const Code& code, unsigned pc) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const auto where = "at byte " + std::to_string(pc);
        const std::string_view message = e.what();
        if (!message.ends_with(where) && !message.contains(where+" ")) throw;
        return;
    }
    throw std::runtime_error("accepted unsafe sibling at " + std::to_string(pc));
}

static Code program(unsigned skip = 0, bool fresh = false) {
    // Use the earlier guarded pair and both conditional texels to
    // construct two new masks. All three guards have real bypasses.
    Code c{0xf4200a06,0xfa00000c,0xbf8cc07f,0x7e080280,0x7e0a0280,
           0x7d840480,0xbe96246a,0xbf880000,
           0xf4240606,0xfa000008,0xbf8cc07f,
           0x7e140302,0x7e200303,0x7e100218,0x7e120219,
           0x7c0210f9,0x06269a0a,0x7c0212f9,0x06269c10,0x88ea1c1a,
           0xbe98246a,0xbf880000};
    auto sample = [&](unsigned mask, unsigned dst) {
        c.insert(c.end(),{0xbeea2400u | mask,0xbf880006,
                          0x1e001410,0x20020011,0x1e002010,0x20000011,
                          0xf09c0808,0x00400000u | (dst<<8),0xbefe046a});
    };
    c.push_back(0x7e26030a);
    sample(26,19);
    c.push_back(0x7e280310);
    sample(28,20);
    c.insert(c.end(),{0xbf8c3f70,0x7c0210f9,0x06269a13,0x7c0212f9,0x06269c14});
    // Exercise both reuse in reverse order and fresh fallback registers.
    const unsigned a = fresh ? 21 : 20, b = fresh ? 22 : 19;
    c.push_back(0x7e00030au | (a<<17));
    c.push_back(0x7e000310u | (b<<17));
    if (skip & 1) c.push_back(0x899a1a1a); // s26:27 ^= itself
    if (skip & 2) c.push_back(0x899c1c1c);
    c.insert(c.end(),{0x88ea1c1a,0xbeea246a,0xbf880000});
    const auto edge = c.size()-1;
    sample(26,a);
    sample(28,b);
    c.insert(c.end(),{0xbf8c3f70,0x7e080300u | a,0x7e0a0300u | b});
    for (auto branch : {size_t(21),edge}) c[branch] += c.size()-branch-1;
    c.push_back(0xbefe0418);
    c[7] += c.size()-8;
    c.insert(c.end(),{0xbefe0416,0xf800180f,0x05040504,0xbf810000});
    return c;
}

int main() {
    const auto active = lower(program());
    check(active.reads.size() == 1);
    // Neither sample is unconditional, and neither arm is the other
    // arm's complement. Both masks may be true for a single lane.
    for (auto text : {"p172 = rdna_compare((join124_19_92", "p180 = rdna_compare((join164_20_132",
                      "p196 = p172 || p180;",
                      "texel232 = ((p20) && (p76) && (p196) && (p172)) ? image0.sample",
                      "texel268 = ((p20) && (p76) && (p196) && (p180)) ? image0.sample",
                      "join240_20_208 = p172 ? as_type<uint>(texel232.w) : r188;",
                      "join276_19_244 = p180 ? as_type<uint>(texel268.w) : r192;",
                      "r284 = join240_20_208;", "r288 = join276_19_244;",
                      "join292_4_200 = p196 ? r284 : r12;", "join292_5_200 = p196 ? r288 : r16;",
                      "join292_4_80 = p76 ? join292_4_200 : r12;",
                      "join296_5 = p20 ? join292_5_80 : r16;"})
        check(active.source.contains(text));
    const auto fresh = lower(program(0,true)).source;
    check(fresh.contains("r284 = join240_21_208;") && fresh.contains("r288 = join276_22_244;"));

    const auto left = lower(program(2)).source;
    check(left.contains("r288 = join244_20_212;") && left.contains("r292 = r192;") &&
          !left.contains("texel272"));
    const auto right = lower(program(1)).source;
    check(right.contains("r288 = r188;") && right.contains("r292 = join280_19_248;") &&
          !right.contains("texel236"));
    const auto neither = lower(program(3)).source;
    check(neither.contains("r292 = r188;") && neither.contains("r296 = r192;") &&
          !neither.contains("texel240") && !neither.contains("texel276"));
    auto c = program();
    c[6] = 0xbe962480;
    check(!lower(c).source.contains("texel"));

    for (auto [index,word,pc] : std::initializer_list<std::array<unsigned,3>>{
        {42,0xbf8c3f71,128}, // incomplete predecessor wait
        {61,0xbeea241a,244}, // wrong second mask
        {62,0xbf880007,244}, // jump over restore
        {69,0xbefe0418,244}, // wrong saved EXEC
        {63,0x1e002810,252}, // coordinates read the first pending texel
        {68,0x00401400,244}, // destinations alias
        {67,0xf09c0c08,244}, // second issue writes two words
        {67,0xf0800808,244}, // implicit derivatives under narrowed EXEC
        {70,0xbf8c3f71,244}, // partial VM drain
        {70,0x7e080314,244}, // consume before drain
        {70,0x7e280280,244}}) { // overwrite before drain
        c = program();
        c[index] = word;
        reject(c,pc);
    }
    c = program(0,true);
    c[48] = 0x7e2e0310; // no fallback for the second sample
    reject(c,244);
    c = program();
    c[51] -= 1; // union edge no longer shares the enclosing restore
    reject(c,204);
}
