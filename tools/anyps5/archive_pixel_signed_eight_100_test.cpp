#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <bit>
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("signed indexed eight at line " + std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned pc, std::string_view reason) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        if (!message.contains("at byte " + std::to_string(pc)) || !message.contains(reason)) throw;
        return;
    }
    throw std::runtime_error("accepted unsafe indexed read");
}

int main() {
    constexpr Word wait = 0xbf8cc07f;
    // The bound is a wrapped DWORD. Compare signed only after subtracting
    // one. Even indices never reach INT_MAX when INT_MIN wraps to it.
    auto body = [](Word i, Word count) {
        return std::bit_cast<int32_t>(i) < std::bit_cast<int32_t>(count-1u);
    };
    check(!body(0,0xffffffffu) && !body(0,0) && !body(0,1));
    check(body(0,2) && !body(2,2) && !body(2,3));
    check(body(0,0x80000000u) && body(0x7ffffffeu,0x80000000u) &&
          body(0x80000000u,0x80000000u) && !body(0,0x80000001u));

    // A generated two-at-a-time loop. s8 is the count, s9 the signed
    // limit and s10 the induction word. The control read owns [0,100).
    const Code loop{
        0xf4200200,0xfa000060,wait,0x8109c108,0xbe8a0380,0x7e000280,
        0xbf04090a,0xbf84000b,                         // exit to export
        0x936b900a,0xb7eb0040,                         // VCC_HI = i*16 + 64
        0xf42c0400,0xd6000000,wait,                    // s16:23
        0x7e000217,0x810a820a,0x7e020210,
        0x7e040211,0x7e060212,0xbf82fff3,
        0xf800180f,0,0xbf810000};
    constexpr auto unknown = "unproven pixel scalar read path";
    reject(loop,40,unknown);
    // Keep the same arithmetic and guard but replace the loop body
    // with one lane-local definition, so the signed comparison is emitted.
    Code simple(loop.begin(),loop.begin()+8);
    simple[7] = 0xbf840001;
    simple.insert(simple.end(),{0x7e000281,0xf800180f,0,0xbf810000});
    const auto signed_test = lower(simple);
    check(signed_test.source.contains("s12 = b0[24] + 4294967295u;") &&
          signed_test.source.contains("p24 = as_type<int>(0u) < as_type<int>(s12);") &&
          signed_test.source.contains("join36_0 = p24 ? r32 : r20;"));
    auto bad = loop;
    bad[2] |= 0x100;
    reject(bad,12,"scalar dataflow");

    // A proven skip retains v0 and owns no indexed payload. Even a known
    // live guard cannot authorize executable back-edge lowering here.
    auto skip = loop;
    skip[6] = 0xbf078080;
    const auto off = lower(skip);
    check(off.reads.size() == 1 && off.reads[0].prefix() && off.reads[0].bytes == 4 &&
          off.reads[0].offset == 96 && off.source.contains("uint4(r20, r20, r20, r20)"));
    bad = skip;
    bad[6] = 0xbf078180;
    reject(bad,40,"scalar dataflow");
    bad[11] = 0xfa000040; // remove the dynamic offset to reach the latch
    reject(bad,72,"");

    // Isolate one unconditional issue. The multiply and add wrap as
    // DWORDs, while extending the resulting address by 32 must not wrap.
    const Code straight{
        0xf4200200,0xfa000060,wait,0x936b9004,0xb7eb0040,
        0xf42c0400,0xd6000000,wait,0x7e000217,
        0xf800180f,0,0xbf810000};
    const auto on = lower(straight);
    check(on.reads.size() == 2 && on.reads[1].bytes == 32 &&
          on.reads[1].soffset && !on.reads[1].prefix());
    for (Word n = 0; n < 8; ++n) {
        auto use = straight;
        use[8] = 0x7e000210+n;
        check(lower(use).source.contains("r32 = b1[" + std::to_string(n) + "]"));
        use[7] |= 0x100;
        reject(use,32,"scalar dataflow");
    }
    // A second issue through VCC_LO shares the drain. Draining only
    // the first issue cannot make the final companion word available.
    auto paired = straight;
    paired.insert(paired.begin()+5,0x936a9004);
    paired.insert(paired.begin()+8,{0xf4280600,0xd4000000});
    paired.insert(paired.begin()+12,0x7e02021b);
    const auto two = lower(paired);
    check(two.reads.size() == 3 && two.reads[2].bytes == 16 &&
          two.source.contains("r44 = b1[7]") && two.source.contains("r48 = b2[3]"));
    paired.erase(paired.begin()+10);
    paired.insert(paired.begin()+8,wait);
    reject(paired,48,"scalar dataflow");
    std::array<Word,5> users{0x1000,16u<<16,8,0x4dfac,0};
    std::array<uint8_t,128> data{};
    Snapshot memory[]{{0x1000,data}};
    auto bind_on = [&] { return archive_graphics::bind(on.reads,users,memory); };
    auto fails = [&](std::string_view reason) {
        try { bind_on(); }
        catch (const Error& e) { check(reason == e.reason); return; }
        throw std::runtime_error("accepted invalid indexed span");
    };
    for (Word i : {0u,2u,0xffffffffu,0xfffffffcu,0x10000000u}) {
        users[4] = i;
        const auto bound = bind_on();
        const Word offset = i*16u+64u;
        check(bound.size() == 2 && bound[0].data.size() == 100 &&
              bound[1].data.data() == data.data()+offset && bound[1].data.size() == 32);
    }
    // Count four reaches the second pair, which crosses the mandatory
    // prefix. An in-bounds descriptor alone cannot supply the extra bytes.
    check(body(2,4) && !body(2,3));
    users[4] = 2;
    const auto all = archive_graphics::bind(two.reads,users,memory);
    check(all.size() == 3 && all[1].data.data() == data.data()+96 &&
          all[2].data.data() == data.data()+32 && all[2].data.size() == 16);
    users[4] = 0xfffffffbu;
    fails("scalar_offset_overflow");
    users[4] = 4;
    fails("buffer_bounds");
    users[4] = 2;
    memory[0].data = std::span(data).first(100);
    check(archive_graphics::bind(off.reads,users,memory).size() == 1);
    fails("missing_range");
}
