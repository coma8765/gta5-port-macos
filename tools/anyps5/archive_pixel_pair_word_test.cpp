#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ShaderRecompiler;
using Code = std::vector<uint32_t>;

static PixelStage translate(const Code& code) {
    return pixel_msl(RdnaInstructionDecoder{}.Decode(code),9);
}

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("pair word control at " + std::to_string(at.line()));
}

int main() {
    // The dword at +28 owns the prefix. The offset x4 for the scale
    // is an exact subspan and must never extend the prefix.
    const Code code{
        0xf4200600,0xfa00001c,0xf4280500,0x08000000,0xbf8cc07f,0xbefc0305,
        0xc8100000,0xc8110001,0xc8140100,0xc8150101,
        0x7c020880,0x8a886a7e,0xbf840016,0xbefe0408,
        0x7c020a80,0x8a886a08,0xbf840012,0xbefe0408,
        0xf4241a80,0xfa000004,0xbf8cc07f,
        0x100408f9,0x1686266a,0x10060af9,0x1686266b,
        0x100a2ef9,0x868606f0,0x7e0c02f2,
        0xf4201a80,0xfa000014,0xbf8cc07f,0xbf076a80,
        0xf800180f,0x06050302,0xbf810000,
        0xbefe0480,0xf8001c00,0,0xbf810000};
    const auto stage = translate(code);
    const auto& source = stage.source;
    check(source.contains("p44 = !(p40);") && source.contains("p60 = p44 && !(p56);"));
    check(source.contains("p112 = p60 ? b0[5] : 0u;"));
    check(source.contains("p124 = 0u != p112;"));
    check(source.contains("if (!p60) discard_fragment();"));
    check(stage.reads.size() == 2 && stage.reads.controls.empty());
    check(stage.reads[0].prefix() && stage.reads[0].offset == 28 && stage.reads[0].bytes == 4);
    check(!stage.reads[1].prefix() && stage.reads[1].bytes == 16);

    // Use the same plan after rebinding. Neither the zero test nor
    // either terminal exit can add a read, even for a mixed wave.
    using namespace ps5::gpu;
    std::array<Word,5> users{0x1000,16u<<16,2,0x4dfac,16};
    uint8_t first[32]{}, moved[32]{};
    moved[23] = 0x80; // integer comparison sees a nonzero sign bit
    const Snapshot memory[]{{0x1000,first},{0x2000,moved}};
    auto run = [&](Word base, bool nonzero) {
        users[0] = base;
        const auto buffers = archive_graphics::bind(stage.reads,users,memory);
        check(buffers.size() == 2 && buffers[0].data.size() == 32 && buffers[1].data.size() == 16);
        Word value;
        std::memcpy(&value,buffers[0].data.data()+20,sizeof(value));
        check(bool(value) == nonzero);
        for (unsigned a = 0; a < 16; ++a)
            for (unsigned b = 0; b < 16; ++b) {
                const unsigned after_first = 15u & ~a;
                const unsigned after_second = after_first & ~(b & after_first);
                unsigned compared = 0;
                for (unsigned bit : {1u,2u,4u,8u}) {
                    const bool keep = !(a & bit) && !(b & bit);
                    const Word live = keep ? value : 0u;
                    if (live != 0) compared |= bit;
                }
                check(compared == (nonzero ? after_second : 0u));
            }
    };
    run(0x1000,false);
    run(0x2000,true);
    auto fails = [&](std::span<const Snapshot> snapshots, std::string_view reason) {
        try { (void)archive_graphics::bind(stage.reads,users,snapshots); }
        catch (const Error& e) { check(reason == e.reason); return; }
        check(false);
    };
    const Snapshot truncated[]{{0x2000,std::span(moved).first(31)}};
    fails(truncated,"missing_range");
    users[2] = 1;
    fails(memory,"buffer_bounds");

    auto reject = [](const Code& bad) {
        try { (void)translate(bad); }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("accepted invalid pair word");
    };
    auto replace = [&](unsigned n, Word bits) {
        auto bad = code;
        bad[n] = bits;
        reject(bad);
    };
    replace(1,0xfa000010); // word only covered by the offset x4
    replace(12,0xbf840015);
    replace(16,0xbf880012); // EXECZ instead of the second SCC0
    replace(20,0xbf8cc17f); // earlier pair still pending
    replace(27,0x7e0c026a); // stale low half between multiply and word
    replace(28,0xf4201a81); // other descriptor
    replace(28,0xf4201ac0); // VCC_HI
    replace(29,0x08000014); // dynamic offset
    replace(29,0xfa000015); // unaligned
    replace(29,0xfa000020); // outside mandatory prefix
    replace(30,0xbf8cc17f); // incomplete LGKM drain
    replace(30,0xbf800000); // missing wait
    replace(31,0xbf076b80); // stale high half
    replace(31,0xbf076a81); // different comparison
    auto changed = code;
    changed.insert(changed.begin()+5,0xbe820380); // descriptor changed before filters
    reject(changed);
    auto suffix = [&](Word extra) {
        auto bad = code;
        bad[12]++;
        bad[16]++;
        bad.insert(bad.begin()+32,extra);
        reject(bad);
    };
    suffix(0x7e0c026a); // conditional VCC_LO cannot escape
    suffix(0x7e0c026b); // VCC_HI was never redefined
    suffix(0xbf840002); // comparison is no eager binding decision
}
