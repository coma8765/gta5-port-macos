#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <bit>
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("signed quad mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned pc, std::string_view reason = {}) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        if (!message.contains("at byte " + std::to_string(pc)) || !message.contains(reason)) throw;
        return;
    }
    throw std::runtime_error("accepted unsafe indexed quad");
}

int main() {
    constexpr Word wait = 0xbf8cc07f;
    // s8 holds the signed bound. The preheader owns six records. VCC_HI
    // starts at two and advances after the quotient has been formed.
    const Code loop{
        0xf42c0600,0xfa000040,0xf4200200,0xfa000030,wait,
        0xbeeb0382,0x7e000218,0xbf04086b,0xbf84000b,
        0x91099f6b,0x87098109,0x8109096b,0x91098109,
        0x816b826b,0x936a9009,
        0xf4280400,0xd4000000,wait,0x7e000213,
        0xbf82fff3,0xf800180f,0,0xbf810000};
    reject(loop,60,"unproven pixel scalar read path");
    auto bad = loop;
    bad[4] |= 0x100;
    reject(bad,24,"scalar dataflow");
    bad[6] = 0x7e000280;
    reject(bad,28,"scalar dataflow");

    // Prove the bypass separately with a constant-false comparison.
    // No scalar payload or replacement of the initialized v0 survives.
    auto empty = loop;
    empty[7] = 0xbf078080;
    const auto skipped = lower(empty);
    check(skipped.reads.size() == 2 && skipped.reads[0].prefix() && skipped.reads[1].prefix());
    check(skipped.source.contains("uint4(r24, r24, r24, r24)") && !skipped.source.contains("r72 ="));
    bad = empty;
    bad[7] = 0xbf078180;
    reject(bad,60,"scalar dataflow");
    bad[16] = 0xfa000010; // resolving one record still cannot authorize the latch
    reject(bad,76);

    // Keep the signed comparison and the old-index arithmetic, removing
    // the memory access and back edge to inspect ordinary lane selection.
    Code pure(loop.begin(),loop.begin()+15);
    pure[8] = 0xbf840007;
    pure.insert(pure.end(),{0x7e00026a,0xf800180f,0,0xbf810000});
    const auto arithmetic = lower(pure);
    const auto& s = arithmetic.source;
    check(s.contains("p28 = as_type<int>(2u) < as_type<int>(b0[12]);"));
    check(s.contains("s36 = as_type<uint>(as_type<int>(2u) >> (31u & 31u))") &&
          s.contains("s40 = s36 & 1u;") && s.contains("s44 = 2u + s40;") &&
          s.contains("s48 = as_type<uint>(as_type<int>(s44) >> (1u & 31u))"));
    check(s.contains("s52 = 2u + 2u;") && s.contains("s56 = s48 * 16u;") &&
          s.contains("r60 = s56;") && s.contains("join64_0 = p28 ? r60 : r24;"));

    auto signed_word = [](Word x) { return std::bit_cast<int32_t>(x); };
    auto enters = [&](Word i, Word count) { return signed_word(i) < signed_word(count); };
    auto offset = [&](Word i) {
        const Word biased = i + (i >> 31);
        return Word(signed_word(biased) >> 1)*16u;
    };
    for (Word i : {0u,1u,2u,3u,0xffffffffu,0xfffffffdu,0x80000000u,0x7fffffffu})
        check(offset(i) == Word(signed_word(i)/2)*16u);
    check(!enters(2,0xffffffffu) && !enters(2,2) && enters(2,3) && !enters(4,3));
    // The even induction sequence wraps before it can reach INT_MAX.
    check(enters(0x7ffffffeu,0x7fffffffu) && enters(0x7ffffffeu+2u,0x7fffffffu));

    // An independent, straight-line SMUL of a supplied quotient can bind
    // the exact record. Its destination is never a prefix owner.
    const Code one{0x936a9004,0xf4280400,0xd4000000,wait,
                   0x7e000210,0xf800180f,0,0xbf810000};
    const auto live = lower(one);
    check(live.reads.size() == 1 && live.reads[0].bytes == 16 &&
          live.reads[0].soffset && !live.reads[0].prefix());
    for (Word n = 0; n < 4; ++n) {
        auto use = one;
        use[4] += n;
        check(lower(use).source.contains("r16 = b0[" + std::to_string(n) + "]"));
        use[3] |= 0x100;
        reject(use,16,"scalar dataflow");
    }
    std::array<Word,5> users{0x1000,16u<<16,7,0x4dfac,0};
    std::array<uint8_t,112> data{};
    Snapshot memory[]{{0x1000,data}};
    auto bind_live = [&] { return archive_graphics::bind(live.reads,users,memory); };
    auto fails = [&](std::string_view reason) {
        try { bind_live(); }
        catch (const Error& e) { check(reason == e.reason); return; }
        throw std::runtime_error("accepted invalid quad span");
    };
    for (Word i : {2u,10u,12u,0x20000002u}) {
        users[4] = i/2;
        const auto bound = bind_live();
        check(bound.size() == 1 && bound[0].data.size() == 16 &&
              bound[0].data.data() == data.data()+offset(i));
    }
    users[4] = 6;
    users[2] = 6;
    fails("buffer_bounds");
    users[2] = 7;
    memory[0].data = std::span(data).first(96);
    const auto bypass = archive_graphics::bind(skipped.reads,users,memory);
    check(bypass.size() == 1 && bypass[0].data.size() == 96);
    check(!enters(12,12) && enters(12,13) && offset(12) == 96);
    fails("missing_range");
    memory[0].data = std::span(data).first(111);
    fails("missing_range");
}
