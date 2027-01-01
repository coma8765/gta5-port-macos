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
    if (!ok) throw std::runtime_error("dual SCC pair control at " + std::to_string(at.line()));
}

int main() {
    // A mandatory dword at +12, then two independently interpolated
    // rejection tests. Both zero masks branch to the disabled export.
    const Code code{
        0xf4200500,0xfa00000c,0xbf8cc07f,0xbefc0304,
        0xc8100000,0xc8110001,0xc8140100,0xc8150101,
        0x7c020880,0x8a886a7e,0xbf840010,0xbefe0408,
        0x7c020a80,0x8a886a08,0xbf84000c,0xbefe0408,
        0xf4241a80,0xfa000004,0xbf8cc07f,
        0x100408f9,0x1686266a,0x10060af9,0x1686266b,
        0x7e080280,0xf800180f,0x04040302,0xbf810000,
        0xbefe0480,0xf8001c00,0,0xbf810000};
    const auto stage = translate(code);
    const auto& source = stage.source;
    check(source.contains("p36 = !(p32);") && source.contains("p52 = p36 && !(p48);"));
    check(source.contains("p64_0 = p52 ? b0[1] : 0u;"));
    check(source.contains("p64_1 = p52 ? b0[2] : 0u;"));
    check(source.contains("r76 = as_type<uint>(saturate(as_type<float>(p64_0) *"));
    check(source.contains("r84 = as_type<uint>(saturate(as_type<float>(p64_1) *"));
    check(source.contains("if (!p52) discard_fragment();"));
    check(stage.reads.size() == 1 && stage.reads[0].prefix() && stage.reads[0].sgpr == 0 &&
          stage.reads[0].offset == 12 && stage.reads[0].bytes == 4);

    // Compare the emitted lane predicates above with the two wave exits
    // for all four-lane subsets, including an uncovered helper on either
    // side of the comparison and a mixed wave with only one survivor.
    for (unsigned exec = 1; exec < 16; ++exec)
        for (unsigned x = 0; x < 16; ++x)
            for (unsigned y = 0; y < 16; ++y) {
                const unsigned first = exec & ~x;
                const unsigned second = first ? first & ~(y & first) : 0;
                unsigned live = 0;
                for (unsigned bit : {1u,2u,4u,8u}) {
                    if (!(exec & bit)) continue;
                    const bool p36 = !(x & bit);
                    const bool p52 = p36 && !(y & bit);
                    if (p52) live |= bit;
                }
                check(live == second);
            }

    // A different allocation must supply both halves through the same
    // mandatory prefix. A snapshot of just the mandatory word is too small.
    using namespace ps5::gpu;
    std::array<Word,4> users{0x1000,16u<<16,1,0x4dfac};
    uint8_t initial[16]{}, moved[16]{};
    initial[4] = 1;
    moved[8] = 2;
    const Snapshot memory[]{{0x1000,initial},{0x2000,moved}};
    auto bind_at = [&](Word base) {
        users[0] = base;
        const auto bindings = archive_graphics::bind(stage.reads,users,memory);
        check(bindings.size() == 1 && bindings.front().data.size() == 16);
        return bindings.front().data;
    };
    check(bind_at(0x1000)[4] == 1);
    check(bind_at(0x2000)[4] == 0 && bind_at(0x2000)[8] == 2);
    const Snapshot short_view[]{{0x200c,std::span(moved).last(4)}};
    try {
        (void)archive_graphics::bind(stage.reads,users,short_view);
        check(false);
    } catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); }

    auto reject = [&](Code bad) {
        try { (void)translate(bad); }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("accepted invalid dual SCC pair");
    };
    auto replace = [&](unsigned n, Word bits) {
        auto bad = code;
        bad[n] = bits;
        reject(bad);
    };
    replace(1,0xfa000004);  // mandatory prefix misses the second half
    replace(2,0xbf800000);  // earlier load still pending
    replace(9,0x8a886a08);  // not entry EXEC
    replace(10,0xbf84000f); // wrong empty target
    replace(11,0xbefe040a); // unrelated installed mask
    replace(13,0x8a886a7e); // second mask loses provenance
    replace(14,0xbf88000c); // EXECZ instead of SCC0
    replace(15,0xbefe0a08); // expand to helpers
    replace(16,0xf4241a81); // different descriptor
    replace(16,0xf4240200); // ordinary SGPR destination
    replace(16,0xf4201a80); // single word
    replace(17,0xfa00000c); // straddles prefix
    replace(17,0xfa000005); // unaligned
    replace(17,0x00000004); // register offset
    replace(18,0xbf8cc17f); // lgkmcnt(1)
    replace(20,0x1686266b); // high word consumed twice
    replace(22,0x1686266a); // low word consumed twice
    replace(23,0x7e08026a); // VCC cannot escape
    replace(28,0xf8001c0f); // enabled empty export
    auto stale = code;
    stale.insert(stale.begin()+3,0xbe810380); // overwrite descriptor word after owner
    reject(stale);
}
