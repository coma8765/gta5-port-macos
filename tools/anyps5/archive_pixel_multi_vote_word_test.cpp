#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("multi-vote word mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, std::string_view reason) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        if (!std::string_view(e.what()).contains(reason)) throw;
        return;
    }
    throw std::runtime_error("accepted unsafe multi-vote read");
}

int main() {
    const Code code{
        0xf424088a,0xfa0000dc,0xbf8cc07f, // s34:35 = buffer(s20)[55:56]
        0x7e000280,0xbf072280,0x85a4807e,0xbeea0424,
        0xbf860009,                       // skip for selector 0
        0xbf072281,0xbf840007,            // skip for selector 1
        0xbf072282,0xbf850005,            // skip unless selector 2
        0xf4201a8a,0xfa0000d0,0xbf8cc07f,
        0x0600d4f9,0x868606f3,            // v0 = -1 + VCC_LO
        0xf800180f,0,0xbf810000};
    const auto stage = lower(code);
    check(stage.reads.size() == 1 && stage.reads[0].sgpr == 20 &&
          stage.reads[0].offset == 220 && stage.reads[0].bytes == 8);
    const auto& source = stage.source;
    check(source.contains("p16 = 0u != b20[55]") && source.contains("p20 = p16 ? true : false") &&
          source.contains("p32 = 1u != b20[55]") && source.contains("p40 = 2u != b20[55]") &&
          source.contains("p48 = (p20) && (p32) && (!p40) ? b20[52] : 0u") &&
          source.contains("as_type<float>(p48)") && source.contains("join68_0_44 = !p40 ? r60 : r12") &&
          source.contains("join68_0_36 = p32 ? join68_0_44 : r12") &&
          source.contains("join68_0 = p20 ? join68_0_36 : r12"));

    // Splitting the three joins must preserve the original value for
    // selectors above 2 and the separate zero and one alternatives.
    auto split = code;
    split.insert(split.begin()+17,{0x10000100,0xbf820001,0x7e0002f2,0xbf820001,0x7e0002f4});
    split[7] = 0xbf86000d;
    split[9] = 0xbf840009;
    split[11] = 0xbf850006;
    const auto branches = lower(split);
    check(branches.reads.size() == 1 && branches.source.contains("join72_0_44") &&
          branches.source.contains("join88_0"));

    // The select survives an EXEC snapshot and the copied mask survives
    // an independent VM wait and multiply. Use a different mask pair.
    auto scheduled = code;
    scheduled[5] = 0x85a8807e; // s40:41
    scheduled[6] = 0xbeea0428;
    scheduled[7] += 2;
    scheduled[9] += 2;
    scheduled.insert(scheduled.begin()+10,{0x7e020280,0x7e040280});
    scheduled.insert(scheduled.begin()+7,{0xbf8c3f70,0x10000100});
    scheduled.insert(scheduled.begin()+6,0xbea0047e);
    scheduled.insert(scheduled.begin()+5,0x7e101100);
    scheduled.insert(scheduled.end()-3,0xbefe0420);
    const auto moved = lower(scheduled);
    check(moved.reads.size() == 1 && moved.source.contains("? b20[52] : 0u"));
    scheduled[7] = 0xbeb0047e; // another independent EXEC save
    scheduled[scheduled.size()-4] = 0xbefe0430;
    check(lower(scheduled).reads.size() == 1);

    // Retain the same prefix across rebinds. No selector is specialized.
    Word users[24]{};
    users[20] = 0x1000;
    users[21] = 16u << 16;
    users[22] = 15;
    users[23] = 0x4dfac;
    std::array<Word,57> data{};
    data[52] = 0x40000000;
    Snapshot memory[]{{0x1000,{reinterpret_cast<const uint8_t*>(data.data()),sizeof(data)}}};
    for (Word mode : {0u,1u,2u,3u,0x80000000u,0xffffffffu}) {
        data[55] = mode;
        data[56] = ~mode;
        const auto bound = archive_graphics::bind(branches.reads,users,memory);
        check(bound.size() == 1 && bound[0].data.size() == 228 && !branches.specialized());
    }
    memory[0].data = memory[0].data.first(224);
    try {
        archive_graphics::bind(stage.reads,users,memory);
        throw std::runtime_error("accepted truncated selector pair");
    } catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); }

    constexpr auto unproven = "unproven pixel scalar read path at byte 48";
    auto invalid = [&](unsigned index, Word replacement) {
        auto bad = code;
        bad[index] = replacement;
        reject(bad,unproven);
    };
    invalid(4,0xbf072380);  // first vote uses the other word
    invalid(7,0xbf870009);  // VCCNZ would skip nonzero selectors
    invalid(9,0xbf850007);  // SCC1 would skip selectors other than one
    invalid(8,0xbf072381);  // second vote uses the other word
    invalid(10,0xbf072382); // third vote uses the other word
    invalid(11,0xbf840005); // reversed SCC edge
    invalid(12,0xf4201a88); // unrelated descriptor
    invalid(13,0xfa0000e4); // first word beyond the mandatory prefix
    invalid(14,0xbf8cc17f); // partial scalar drain
    invalid(16,0x868606f2); // different addend
    auto bad = code;
    // The prefix belongs to the original s20:23, even if the conditional
    // instruction still names the same four registers.
    bad.insert(bad.begin()+4,{0xbe9403ff,0x1000});
    reject(bad,"unproven pixel scalar read path at byte 56");
    bad = code;
    bad[2] |= 0x100;
    reject(bad,"at byte 16");
    bad = code;
    bad.insert(bad.begin()+17,0x7e00026a); // VCC_LO must not escape
    reject(bad,"at byte 68");
    bad = code;
    for (unsigned n : {7u,9u,11u}) bad[n] += 2;
    bad.insert(bad.begin()+17,{0xea6a2000,0x80050000});
    reject(bad,"unproven conditional typed buffer view at byte 68");
}
