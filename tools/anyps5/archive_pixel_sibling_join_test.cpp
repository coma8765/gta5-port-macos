#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using Code = std::vector<uint32_t>;

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("sibling join mismatch at line " + std::to_string(site.line()));
}

static void reject(const Code& code, unsigned pc) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const auto where = "at byte " + std::to_string(pc);
        const std::string_view message = e.what();
        if (!message.ends_with(where) && !message.contains(where+" ")) throw;
        return;
    }
    throw std::runtime_error("accepted unsafe join at " + std::to_string(pc));
}

// Each stage consumes the previous pair after vmcnt(0), including
// fallback lanes. All union branches share one restore from s24:25.
static Code chain(unsigned count, unsigned skip = 0, unsigned gap = 0) {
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
    std::vector<size_t> edges{21};
    c.push_back(0x7e26030a);
    sample(26,19);
    c.push_back(0x7e280310);
    sample(28,20);
    c.push_back(0xbf8c3f70);
    for (unsigned n = 0; n < count; ++n) {
        c.insert(c.end(),{0x7c0210f9,0x06269a13,0x7c0212f9,0x06269c14});
        if (n+1 == count && (skip & 1)) c.push_back(0x899a1a1a);
        if (n+1 == count && (skip & 2)) c.push_back(0x899c1c1c);
        c.insert(c.end(),{0x88ea1c1a,0xbeea246a,0xbf880000});
        edges.push_back(c.size()-1);
        sample(26,19);
        sample(28,20);
        if (n+1 == count && gap == 1) c.push_back(0x921a9688);
        if (n+1 == count && gap == 2) c.insert(c.end(),{0xbe9a03ff,0x3f800000});
        c.insert(c.end(),{0xbf8c3f70,0x7e080313,0x7e0a0314});
    }
    for (auto edge : edges) c[edge] += c.size()-edge-1;
    c.push_back(0xbefe0418);
    c[7] += c.size()-8;
    c.insert(c.end(),{0xbefe0416,0xf800180f,0x05040504,0xbf810000});
    return c;
}

int main() {
    // Mixed activity: neither mask substitutes for the other. The two
    // arm fallbacks are the previous joins, not the original seeds.
    const auto source = lower(chain(2)).source;
    for (auto text : {"p284 = rdna_compare((join232_19_200", "p292 = rdna_compare((join268_20_236",
                      "p300 = p284 || p292;",
                      "texel336 = ((p20) && (p76) && (p188) && (p300) && (p284)) ? image0.sample",
                      "texel372 = ((p20) && (p76) && (p188) && (p300) && (p292)) ? image0.sample",
                      "join344_19_312 = p284 ? as_type<uint>(texel336.w) : join232_19_200;",
                      "join380_20_348 = p292 ? as_type<uint>(texel372.w) : join268_20_236;",
                      "r388 = join344_19_312;", "r392 = join380_20_348;",
                      "join396_4_304 = p300 ? r388 : r276;",
                      "join396_5_304 = p300 ? r392 : r280;",
                      "join396_4_192 = p188 ? join396_4_304 : r12;",
                      "join396_4_80 = p76 ? join396_4_192 : r12;",
                      "join400_4 = p20 ? join396_4_80 : r12;"})
        check(source.contains(text));
    const auto right = lower(chain(2,1)).source;
    check(!right.contains("texel340") && right.contains("r392 = join232_19_200;") &&
          right.contains("r396 = join384_20_352;"));
    const auto left = lower(chain(2,2)).source;
    check(!left.contains("texel376") && left.contains("r392 = join348_19_316;") &&
          left.contains("r396 = join268_20_236;"));
    const auto neither = lower(chain(2,3)).source;
    check(neither.contains("p308 = false || false;") && neither.contains("r396 = join232_19_200;") &&
          neither.contains("r400 = join268_20_236;"));
    auto c = chain(2);
    c[6] = 0xbe962480;
    check(!lower(c).source.contains("texel"));

    // Nine unrolled stages. A constant may replace the first mask only
    // after both restores. Check the innermost join reaches its parent.
    for (unsigned gap : {0u,1u,2u}) {
        const auto deep = lower(chain(9,0,gap)).source;
        const auto pc = std::to_string(1180+4*gap);
        check(deep.contains("join" + pc + "_4_1088 = p1084 ?") &&
              deep.contains("p972 ? join" + pc + "_4_1088 :"));
    }

    for (auto [index,word,pc] : std::initializer_list<std::array<unsigned,3>>{
        {77,0xbf880014,308}, // bypass no longer reaches the shared restore
        {79,0xbf880007,308}, // first arm jumps over its restore
        {86,0xbefe0418,308}, // restore a different pair
        {87,0xbeea241a,308}, // second save uses the first mask
        {89,0x1e002610,356}, // pending first texel used as a coordinate
        {94,0x00401300,348}, // second issue overwrites the first
        {96,0xbf8c3f71,308}, // incomplete VM drain
        {96,0x7e080313,308}, // consume the first result before the wait
        {97,0xbe980380,388}, // clobber the protected outer save
        {99,0xbefe0416,84}}) { // stale common restore
        c = chain(2);
        c[index] = word;
        reject(c,pc);
    }
    c = chain(2,0,1);
    c[96] = 0x921c9688; // wrong constant destination
    reject(c,308);
    c = chain(2,0,2);
    c[98] = 0xbf8c3f71;
    reject(c,308);
}
