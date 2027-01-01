#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("guarded sample mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

int main() {
    // Generate a shorter guard with interpolated XY and constant Z.
    // A retired volume sample supplies the original blue channel in v8.
    // The varying arm adjusts Y and uses explicit level zero.
    const Code code{
        0xbefc030c,0xbe98047e,0xbefe0a7e,
        0xc8100000,0xc8140100,0xc8110001,0xc8150101,0x7e0c0280,
        0xf0800410,0x00400804,0xbf8c3f70,
        0x7c080af2,0xbe96246a,0xbf880004,
        0x060a0af2,0xf09c0410,0x00400804,0xbf8c3f70,
        0xbefe0416,0xbefe0418,0xf800180f,0x08080808,0xbf810000};
    const auto mixed = lower(code);
    check(mixed.samples.size() == 1 && mixed.samples[0] == Sample{{-1,0},{-1,8},true});
    check(mixed.source.contains("texel60 = (p44) ? image0.sample(state0, float3("));
    check(mixed.source.contains("as_type<float>(r56), as_type<float>(r28)), level(0.0f)"));
    check(mixed.source.contains("join72_8 = p44 ? as_type<uint>(texel60.z) : as_type<uint>(texel32.z);"));
    check(mixed.source.contains("uint4(join72_8, join72_8, join72_8, join72_8)"));

    auto reject = [](const Code& bad, unsigned pc) {
        try { (void)lower(bad); }
        catch (const LoweringError& e) {
            check(std::string_view(e.what()).contains("at byte " + std::to_string(pc) + " "));
            return;
        }
        throw std::runtime_error("accepted unverified sample");
    };

    // #2438. A varying comparison can split a quad. The guarded add
    // updates v5 only on participating lanes. Neither using the old v5
    // nor extending the add to helpers proves the implicit gradients.
    auto implicit = code;
    implicit[15] = 0xf0800410;
    reject(implicit,60);
    implicit[12] = 0xbe96247e; // AND with EXEC retains the entire quad
    const auto full = lower(implicit);
    check(full.source.contains("texel60 = (true) ? image0.sample"));
    check(!full.source.contains("level(") && full.source.contains("uint4(as_type<uint>(texel60.z)"));
    implicit[12] = 0xbe962480; // empty arm skips both issue and wait
    const auto empty = lower(implicit);
    check(!empty.source.contains("texel60") && empty.source.contains("uint4(as_type<uint>(texel32.z)"));

    auto bad = code;
    bad[16] = 0x00400805; // undefined last coordinate
    reject(bad,60);
    bad = code;
    bad[16] = 0x00200804; // sampler overlaps image
    reject(bad,60);

    // Two arm-local reads. VM_CNT=1 releases v8 but not v7.
    auto pair = code;
    pair[13] += 4;
    pair.insert(pair.begin()+17,{0xf09c0410,0x00400704,0xbf8c3f71,0x7e120308});
    check(lower(pair).source.contains("join88_8 = p44 ? as_type<uint>(texel60.z) : as_type<uint>(texel32.z);"));
    pair[20] = 0x7e120307;
    reject(pair,80);
    pair[20] = 0x7e120308;
    pair[21] = 0xbf8c3f71; // v7 still pending at restore
    reject(pair,92); // queue join checked after the restore
}
