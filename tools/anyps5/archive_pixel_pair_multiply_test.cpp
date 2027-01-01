#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <bit>
#include <source_location>

using namespace archive_graphics;
using namespace ShaderRecompiler;
using Code = std::vector<uint32_t>;

static PixelStage translate(const Code& code) {
    return pixel_msl(RdnaInstructionDecoder{}.Decode(code),9);
}

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("pair multiply control at " + std::to_string(at.line()));
}

int main() {
    // One mandatory prefix covers the VCC pair. The separate x4 read
    // uses an offset from s4 and supplies the multiplier in s23.
    const Code code{
        0xf4200600,0xfa00000c,0xf4280500,0x08000000,0xbf8cc07f,0xbefc0305,
        0xc8100000,0xc8110001,0xc8140100,0xc8150101,
        0x7c020880,0x8a886a7e,0xbf840011,0xbefe0408,
        0x7c020a80,0x8a886a08,0xbf84000d,0xbefe0408,
        0xf4241a80,0xfa000004,0xbf8cc07f,
        0x100408f9,0x1686266a,0x10060af9,0x1686266b,
        0x100a2ef9,0x868606f0,0xf800180f,0x05050302,0xbf810000,
        0xbefe0480,0xf8001c00,0,0xbf810000};
    const auto stage = translate(code);
    const auto& source = stage.source;
    check(stage.reads.size() == 2 && stage.reads[0].prefix() && stage.reads[1].soffset);
    check(source.contains("p44 = !(p40);") && source.contains("p60 = p44 && !(p56);"));
    check(source.contains("p72_1 = p60 ? b0[2] : 0u;"));
    // The high-half consumer sees the old v5, the export sees the new one.
    check(source.contains("r92 = as_type<uint>(saturate(as_type<float>(p72_1) * "
                          "-as_type<float>(as_type<uint>(in.attr0.y))))"));
    check(source.contains("r100 = as_type<uint>(as_type<float>(1056964608u) * as_type<float>(b1[3]));"));
    check(source.contains("if (!p60) discard_fragment();") &&
          source.contains("uint4(r84, r92, r100, r100)"));

    // Rebind the offset between draws and evaluate the checked expression
    // over the actual bound words. The two zero-mask exits produce no
    // export, including when the surviving subsets are disjoint.
    std::array<uint32_t,5> users{0x1000,16u<<16,3,0x4dfac,16};
    std::array<float,12> data{};
    data[7] = -6.0f;
    data[11] = 10.0f;
    const ps5::gpu::Snapshot memory[]{
        {0x1000,{reinterpret_cast<const uint8_t*>(data.data()),sizeof(data)}}};
    auto run = [&](unsigned offset, float expected) {
        users[4] = offset;
        const auto buffers = archive_graphics::bind(stage.reads,users,memory);
        const ScalarOffset value{{{ScalarOffset::loaded,1,3}}};
        const auto scale = std::bit_cast<float>(resolve_word(value,stage.reads,buffers,users));
        for (unsigned x = 0; x < 16; ++x)
            for (unsigned y = 0; y < 16; ++y) {
                const unsigned first = 15u & ~x;
                const unsigned second = first & ~(y & first);
                for (unsigned bit : {1u,2u,4u,8u}) {
                    const bool keep = !(x & bit) && !(y & bit);
                    const float old = -17.0f;
                    check((keep ? 0.5f*scale : old) == ((second & bit) ? expected : old));
                }
            }
    };
    run(16,-3.0f);
    run(32,5.0f);

    // Overwrite the low product instead. Only that export component changes.
    auto alias = code;
    alias[25] = 0x10042ef9;
    check(translate(alias).source.contains("uint4(r100, r92, as_type<uint>(in.attr0.y), "
                                           "as_type<uint>(in.attr0.y))"));

    auto reject = [](const Code& bad) {
        try { (void)translate(bad); }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("accepted invalid pair multiply");
    };
    auto replace = [&](unsigned index, uint32_t word) {
        auto bad = code;
        bad[index] = word;
        reject(bad);
    };
    replace(4,0xbf8cc17f);  // x4 still pending on the first exit
    replace(12,0xbf840010); // first bypass misses disabled export
    replace(16,0xbf84000c); // second bypass misses disabled export
    replace(20,0xbf8cc17f); // pair still pending
    replace(25,0x100ad4f9); // expired VCC
    replace(25,0x100a2cf9); // different word of x4
    replace(25,0x100a06f9); // user register
    replace(26,0x868606f1); // -0.5
    replace(26,0x868626f0); // clamp
    replace(26,0x868646f0); // output scale
    replace(26,0x968606f0); // negate scalar
    replace(26,0x868600f0); // subword destination
    auto stale = code;
    stale.insert(stale.begin()+5,0xbe970380); // replace s23 with a literal
    reject(stale);
    auto delayed = code;
    delayed[12]++;
    delayed[16]++;
    delayed.insert(delayed.begin()+25,0x7e0c0280); // no longer adjacent
    reject(delayed);
    auto escape = code;
    escape[12]++;
    escape[16]++;
    escape.insert(escape.begin()+27,0x7e0c026b); // VCC_HI cannot escape the pair
    reject(escape);
}
