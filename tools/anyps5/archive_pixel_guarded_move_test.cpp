#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using Code = std::vector<uint32_t>;

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("guarded move mismatch at line " + std::to_string(site.line()));
}

static void reject(const Code& code, unsigned pc) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const auto where = "at byte " + std::to_string(pc);
        const std::string_view message = e.what();
        if (!message.ends_with(where) && !message.contains(where+" ")) throw;
        return;
    }
    throw std::runtime_error("accepted unsafe move at " + std::to_string(pc));
}

int main() {
    // The unconditional prefix covers a guarded pair. Compare the two
    // position components with its words, then enter the union of masks.
    const Code code{
        0xf4200a06,0xfa00000c,0xbf8cc07f,0x7e080280,0x7e0a0280,
        0x7d840480,0xbe96246a,0xbf880026,
        0xf4240606,0xfa000008,0xbf8cc07f,
        0x7e140302,0x7e200303,0x7e100218,0x7e120219,
        0x7c0210f9,0x06269a0a,0x7c0212f9,0x06269c10,0x88ea1c1a,
        0xbe98246a,0xbf880017,
        // Seed v19, conditionally replace it, then do the same for v20.
        0x7e26030a,0xbeea241a,0xbf880006,
        0x1e001410,0x20020011,0x1e001410,0x20000011,
        0xf09c0808,0x00401300,0xbefe046a,
        0x7e280310,0xbeea241c,0xbf880006,
        0x1e002010,0x20020011,0x1e002010,0x20000011,
        0xf09c0808,0x00401400,0xbefe046a,
        0xbf8c3f70,0x7e080313,0x7e0a0314,0xbefe0418,0xbefe0416,
        0xf800180f,0x05040504,0xbf810000};
    const auto stage = lower(code);
    check(stage.reads.size() == 1);
    const auto& source = stage.source;
    for (auto text : {"r52 = p32_0;", "r56 = p32_1;", "p76 = p60 || p68;",
                      "r88 = r44;", "r128 = r48;",
                      "texel116 = ((p20) && (p76) && (p60)) ? image0.sample",
                      "texel156 = ((p20) && (p76) && (p68)) ? image0.sample",
                      "join124_19_92 = p60 ? as_type<uint>(texel116.w) : r88;",
                      "join164_20_132 = p68 ? as_type<uint>(texel156.w) : r128;",
                      "r172 = join124_19_92;", "r176 = join164_20_132;",
                      "join180_4_80 = p76 ? r172 : r12;", "join180_5_80 = p76 ? r176 : r16;",
                      "join184_4 = p20 ? join180_4_80 : r12;", "join184_5 = p20 ? join180_5_80 : r16;"})
        check(source.contains(text));

    // An independent scalar literal may separate the last restore and
    // drain. It cannot consume a pending value or change EXEC.
    auto c = code;
    c.insert(c.begin()+42,{0xbe9c03ff,0x41000000});
    c[7] += 2;
    c[21] += 2;
    const auto delayed = lower(c).source;
    check(delayed.contains("r180 = join124_19_92;") && delayed.contains("r184 = join164_20_132;"));

    // Explicitly bypass either, both, or neither of the two issues.
    // The first skipped arm must leave the original v19, and the second
    // must leave v20 even if the first sample is still outstanding.
    for (unsigned skip = 0; skip < 4; ++skip) {
        c = code;
        if (skip & 1) c[23] = 0xbeea2480;
        if (skip & 2) c[33] = 0xbeea2480;
        const auto out = lower(c).source;
        check(out.contains("texel116") == !(skip & 1));
        check(out.contains("texel156") == !(skip & 2));
        check(out.contains(skip & 1 ? "r172 = r88;" : "r172 = join124_19_92;"));
        check(out.contains(skip & 2 ? "r176 = r128;" : "r176 = join164_20_132;"));
    }
    c = code;
    c[6] = 0xbe962480;
    const auto empty = lower(c).source;
    check(!empty.contains("texel") && !empty.contains("p32_"));

    for (auto [index,word,pc] : std::initializer_list<std::array<unsigned,3>>{
        {32,0x7e280313,128}, // move reads the first pending sample
        {32,0x7e280300,128}, // v0 exists only inside the first arm
        {32,0x7e28031f,128}, // undefined source
        {35,0x1e002613,140}, // pending v19 used as a coordinate
        {42,0xbf8c3f71,128}, // partial wait
        {42,0xbf800000,128}, // missing wait
        {40,0x00401300,128}, // wrong second destination
        {34,0xbf880007,128}, // bypass the second restore
        {41,0xbefe041a,128}, // restore another mask
        {39,0xf09c0c08,128}, // extra result
        {10,0xbf8cc17f,32}}) { // prior pair never published
        c = code;
        c[index] = word;
        reject(c,pc);
    }
    // A VM issue predating the siblings cannot be retired by either
    // restore, even if its destination is independent of both samples.
    c = code;
    c.insert(c.begin()+19,{0xf09c0808,0x00401508,0xbf8c3f71});
    c[7] += 3;
    reject(c,140);
    c[21] = 0xbf8c3f70;
    check(lower(c).source.contains("r140 = r48;"));
    c = code;
    c[32] = 0x7e260310; // second fallback aliases the first pending VGPR
    c[40] = 0x00401300;
    reject(c,128);
    c = code;
    c.insert(c.begin()+42,0x7e0c0314); // move before vmcnt(0)
    ++c[7];
    ++c[21];
    reject(c,128);
    c = code;
    c.insert(c.begin()+46,0x7e080314); // parent bypass has no v20 definition
    ++c[7];
    reject(c,184);
}
