#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("final sample mismatch at line "+std::to_string(site.line()));
}

int main() {
    // An unconditional RGBA sample supplies the bypass. The arm uses
    // its own scratch values before the final RGB request. Neither these
    // temporaries nor the inactive sample's zero may replace the old RGB.
    const Code code{
        0xf4240a06,0xfa00001c,0xbf8cc07f,
        0x7e080228,0x7e0a0229,0xf09c0f08,0x00400004,0xbf8c3f70,
        0x7c0800f2,0xbe96246a,0xbf880005,
        0x7e000281,0x7e020282,0x7e040283,
        0xf09c0708,0x00400003,0xbefe0416,0xbf8c3f70,
        0xf800180f,0x03020100,0xbf810000};
    const auto mixed = lower(code);
    check(mixed.source.contains("texel56 = (p32) ? image0.sample"));
    for (unsigned n = 0; n < 3; ++n) {
        const std::string channel(1,"xyz"[n]);
        check(mixed.source.contains("join64_"+std::to_string(n)+" = p32 ? as_type<uint>(texel56."+
                                   channel+") : as_type<uint>(texel20."+channel+");"));
    }
    check(mixed.source.contains("uint4(join64_0, join64_1, join64_2, as_type<uint>(texel20.w))"));
    auto uniform = code;
    uniform[9] = 0xbe96247e;
    const auto full = lower(uniform);
    check(full.source.contains("uint4(as_type<uint>(texel56.x), as_type<uint>(texel56.y), "
                               "as_type<uint>(texel56.z), as_type<uint>(texel20.w))"));
    uniform[9] = 0xbe962480;
    const auto empty = lower(uniform);
    check(!empty.source.contains("texel56") &&
          empty.source.contains("uint4(as_type<uint>(texel20.x), as_type<uint>(texel20.y), "
                                "as_type<uint>(texel20.z), as_type<uint>(texel20.w))"));

    auto reject = [](const Code& bad, unsigned pc) {
        try { (void)lower(bad); }
        catch (const LoweringError& e) {
            check(std::string_view(e.what()).contains("at byte "+std::to_string(pc)+" "));
            return;
        }
        throw std::runtime_error("accepted malformed final sample");
    };
    auto bad = code;
    bad.insert(bad.begin()+17,0x7e0e0280); // even an unrelated move delays the drain
    reject(bad,68);
    bad = code;
    bad[7] = 0xbf8c3f71; // stale bypass sample at the compare
    reject(bad,32);
    bad = code;
    bad[10]++; // bypass jumps past the restore
    reject(bad,40);

    // All masks still need the prefix that supplies the original coordinates.
    std::array<Word,16> users{};
    users[12] = 0x2000;
    users[13] = 16u<<16;
    users[14] = 3;
    users[15] = 0x4dfac;
    std::array<uint8_t,36> data{};
    for (const auto* stage : {&mixed,&full,&empty}) {
        Snapshot memory[]{{0x2000,data}};
        check(stage->reads.size() == 1 && stage->reads[0].prefix());
        check(archive_graphics::bind(stage->reads,users,memory).front().data.size() == 36);
        memory[0] = {0x201c,std::span(data).last(8)};
        try { (void)archive_graphics::bind(stage->reads,users,memory); }
        catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); continue; }
        throw std::runtime_error("accepted missing coordinate prefix");
    }
}
