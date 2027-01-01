#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <algorithm>
#include <source_location>

using namespace archive_graphics;
using namespace ShaderRecompiler;
using Code = std::vector<uint32_t>;

static PixelStage translate(const Code& code) {
    return pixel_msl(RdnaInstructionDecoder{}.Decode(code),9);
}

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("second multiply control at " + std::to_string(at.line()));
}

int main() {
    // Independent interpolants drive the two empty exits. v2 and v3
    // receive the clamped products, then v2 is replaced in place.
    const Code code{
        0xf4200600,0xfa00001c,0xf4280500,0x08000000,0xbf8cc07f,0xbefc0305,
        0xc8100000,0xc8110001,0xc8140100,0xc8150101,
        0x7c020880,0x8a886a7e,0xbf840017,0xbefe0408,
        0x7c020a80,0x8a886a08,0xbf840013,0xbefe0408,
        0xf4241a80,0xfa000004,0xbf8cc07f,
        0x100408f9,0x1686266a,0x10060af9,0x1686266b,
        0x100a2ef9,0x868606f0,0x7e0c02f2,
        0xf4201a80,0xfa000014,0xbf8cc07f,0xbf076a80,
        0x10040702,0xf800180f,0x06050302,0xbf810000,
        0xbefe0480,0xf8001c00,0,0xbf810000};
    const auto stage = translate(code);
    const auto& source = stage.source;
    check(source.contains("p44 = !(p40);") && source.contains("p60 = p44 && !(p56);"));
    check(source.contains("p72_0 = p60 ? b0[1] : 0u;"));
    check(source.contains("p72_1 = p60 ? b0[2] : 0u;"));
    check(source.contains("r84 = as_type<uint>(saturate(as_type<float>(p72_0) *"));
    check(source.contains("r92 = as_type<uint>(saturate(as_type<float>(p72_1) *"));
    check(source.contains("p124 = 0u != p112;"));
    check(source.contains("r128 = as_type<uint>(as_type<float>(r84) * as_type<float>(r92));"));
    check(source.contains("if (!p60) discard_fragment();"));
    check(source.contains("uint4(r128, r92, r100, r108)"));
    check(stage.reads.size() == 2 && stage.reads.controls.empty());

    // Resolve the two source words through the actual prefix. Compare
    // the emitted lane formula to a wave taking either exit or neither.
    const uint32_t users[]{0x1000,16u<<16,2,0x4dfac,16};
    const float data[]{0,2,0.5f,0,0,0,0,4};
    const ps5::gpu::Snapshot memory[]{
        {0x1000,{reinterpret_cast<const uint8_t*>(data),sizeof(data)}}};
    const auto bound = archive_graphics::bind(stage.reads,users,memory);
    check(bound.size() == 2 && bound.front().data.size() == sizeof(data));
    float pair[2];
    std::memcpy(pair,bound.front().data.data()+4,sizeof(pair));
    for (unsigned mask : {1u,5u,15u})
        for (unsigned a = 0; a < 16; ++a)
            for (unsigned b = 0; b < 16; ++b) {
                const unsigned first = mask & ~a;
                const unsigned live = first ? first & ~(b & first) : 0;
                for (unsigned bit : {1u,2u,4u,8u}) {
                    const float x = (a & bit) ? 1.f : -0.75f;
                    const float y = (b & bit) ? 1.f : -0.5f;
                    const bool keep = (mask & bit) && !(0.f < x) && !(0.f < y);
                    const auto low = std::clamp((keep ? pair[0] : 0.f) * -x,0.f,1.f);
                    const auto high = std::clamp((keep ? pair[1] : 0.f) * -y,0.f,1.f);
                    // Inactive lanes do not export even a computed zero.
                    check(keep == bool(live & bit));
                    if (keep) check(low * high == 0.25f);
                }
            }

    // Rename the high product. No physical VGPR number is special.
    auto renamed = code;
    renamed[23] = 0x10120af9;
    renamed[32] = 0x10041302;
    renamed[34] = 0x06050902;
    check(translate(renamed).source.contains("uint4(r128, r92, r100, r108)"));

    auto reject = [](const Code& bad) {
        try { (void)translate(bad); }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("accepted invalid second multiply");
    };
    auto replace = [&](unsigned n, uint32_t word) {
        auto bad = code;
        bad[n] = word;
        reject(bad);
    };
    replace(12,0xbf840016); // first exit misses the disabled export
    replace(16,0xbf880013); // second exit is not SCC0
    replace(20,0xbf8cc17f); // pair still pending
    replace(30,0xbf8cc17f); // word still pending
    replace(23,0x10040af9); // high product destroys low
    replace(25,0x10042ef9); // scale destroys low
    replace(25,0x10062ef9); // scale destroys high
    replace(27,0x7e0402f2); // move destroys low
    replace(27,0x7e0602f2); // move destroys high
    replace(32,0x10040b02); // use the scale instead of high
    replace(32,0x10040502); // square the low product
    replace(32,0x1004066a); // stale VCC_LO
    replace(32,0x06040702); // add instead of multiply
    replace(32,0x10060702); // replace high instead of low
    auto extended = [&](unsigned index, uint32_t bits) {
        auto bad = code;
        bad[12]++;
        bad[16]++;
        bad.insert(bad.begin()+index,bits);
        reject(bad);
    };
    extended(32,0x7e100280); // delayed product
    extended(33,0x10040702); // permission expires immediately
    extended(33,0x7e10026a); // word retirement still applies
    auto sdwa = code;
    sdwa[12]++;
    sdwa[16]++;
    sdwa[32] = 0x100406f9;
    sdwa.insert(sdwa.begin()+33,0x06062602); // clamped destination
    reject(sdwa);
}
