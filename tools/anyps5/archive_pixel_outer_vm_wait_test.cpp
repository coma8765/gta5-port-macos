#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using Code = std::vector<uint32_t>;

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

int main() {
    Code code{0x7e060280,0x7e080280,0x7d840480,
              0x7e000281,0x7e020282,0x7e040283,
              0xbe96246a,0xbf880002,0xf09c0708,0x00400003,
              0xbefe0416,0xbf8c3f70,0xf800180f,0x00020100,0xbf810000};
    auto check = [](bool ok, std::source_location site = std::source_location::current()) {
        if (!ok) throw std::runtime_error("outer VM wait mismatch at line "+std::to_string(site.line()));
    };
    const auto mixed = lower(code);
    const auto& source = mixed.source;
    check(mixed.samples.size() == 1 && source.contains("texel32 = (p8) ? image0.sample"));
    check(source.contains("join40_0 = p8 ? as_type<uint>(texel32.x) : r12;"));
    check(source.contains("join40_1 = p8 ? as_type<uint>(texel32.y) : r16;"));
    check(source.contains("join40_2 = p8 ? as_type<uint>(texel32.z) : r20;"));
    check(source.contains("uint4(join40_0, join40_1, join40_2, join40_0)"));

    auto uniform = code;
    uniform[6] = 0xbe96247e; // EXEC
    const auto selected = lower(uniform);
    check(selected.samples.size() == 1 && !selected.source.contains("join40"));
    check(selected.source.contains("uint4(as_type<uint>(texel32.x), as_type<uint>(texel32.y), "
                                   "as_type<uint>(texel32.z), as_type<uint>(texel32.x))"));
    uniform[6] = 0xbe962480; // empty
    const auto skipped = lower(uniform);
    check(skipped.samples.empty() && !skipped.source.contains("texel"));
    check(skipped.source.contains("uint4(r12, r16, r20, r12)"));

    auto reject = [&](Code bad, unsigned pc) {
        try { (void)lower(bad); }
        catch (const LoweringError& e) {
            check(std::string_view(e.what()).contains("at byte "+std::to_string(pc)+" "));
            return;
        }
        throw std::runtime_error("accepted malformed outer exit");
    };
    for (unsigned n = 3; n < 6; ++n) {
        auto bad = code;
        bad[n] = 0x7e0c0280; // no saved destination
        reject(bad,44);
    }
    for (auto [index,word] : {std::pair{8,0xf09c0308u}, {9,0x00400103u},
                              {11,0xbf8c3f71u}, {11,0xbf8cc07fu}, {11,0x7e0a0300u}}) {
        auto bad = code;
        bad[index] = word;
        reject(bad,44);
    }
    auto wrong = code;
    wrong[10] = 0xbefe0418;
    reject(wrong,28);

    // A second outstanding request on either side of the split defeats
    // the single-serial proof, even with disjoint destinations.
    for (unsigned pos : {6u,8u}) {
        auto extra = code;
        if (pos == 8) extra[7] += 2;
        extra.insert(extra.begin()+pos,{0xf09c0808,0x00400603});
        reject(extra,52);
    }
}
