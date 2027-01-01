#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("single EXEC pair mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& words) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(words));
}

static void reject(const Code& words, unsigned pc) {
    try { lower(words); }
    catch (const std::runtime_error& e) {
        const auto where = "at byte " + std::to_string(pc);
        const std::string_view message = e.what();
        if (!message.ends_with(where) && !message.contains(where+" ")) throw;
        return;
    }
    throw std::runtime_error("accepted unsafe single EXEC pair");
}

static void exercise(bool vcc) {
    constexpr Word wait = 0xbf8cc07f;
    const Word dst = vcc ? 106 : 24;
    // Unconditional dword at +12 owns [0,16). Interleave a VGPR move
    // before the scalar drain. Both words are consumed only by live lanes.
    const Code code{
        0xf4200a00,0xfa00000c,wait,0x7e000280,0x7e020280,
        0x7d840480,0xbea2246a,0xbf880006,
        0xf4240000u | (dst<<6),0xfa000008,0x7e080281,wait,
        0x7e000200u | dst,0x7e020201u | dst,0xbefe0422,
        0xf800180f,0x01000100,0xbf810000};
    const auto stage = lower(code);
    check(stage.reads.size() == 1 && stage.reads[0].offset == 12 && stage.reads[0].bytes == 4);
    check(stage.source.contains("p32_0 = ") && stage.source.contains(" ? b0[2] : 0u;") &&
          stage.source.contains("p32_1 = ") && stage.source.contains(" ? b0[3] : 0u;") &&
          stage.source.contains("join56_0") && stage.source.contains("join56_1"));
    Word users[]{0x2000,16u<<16,1,0x4dfac};
    std::array<uint8_t,16> data{};
    Snapshot memory[]{{0x2000,data}};
    auto bind_draw = [&] { return archive_graphics::bind(stage.reads,users,memory); };
    check(bind_draw().front().data.size() == 16);
    auto stale = [&] {
        try { bind_draw(); }
        catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); return; }
        throw std::runtime_error("accepted stale pair binding");
    };
    users[0] += 256;
    stale();
    users[0] -= 256;
    memory[0].data = std::span(data).first(15);
    stale();

    auto bad = code;
    bad[1] -= 4; // only the low word covered
    reject(bad,32);
    bad[6] = 0xbea22480; // EXEC is empty. No pair, no extension.
    const auto skipped = lower(bad);
    check(skipped.reads.size() == 1 && skipped.reads.front().offset == 8 &&
          !skipped.source.contains("p32_"));
    bad[6] = 0xbea2247e; // entry EXEC is nonempty. Ordinary scalar load.
    check(lower(bad).reads.size() == 2);
    for (auto [index,value] : std::initializer_list<std::pair<unsigned,Word>>{
        {8,code[8] | 2u}, // different descriptor
        {11,wait | 0x100}, // incomplete drain
        {10,0xbf820001}, // bypass the wait
        {10,0xbe94246a}, // change EXEC
        {10,0xbe800380u | (dst<<16)}, // overwrite a pending destination
        {12,0xbe800380u | ((dst+1)<<16)}, // partial replacement
        {12,0xbf860001}}) { // consume as a wave vote
        bad = code;
        bad[index] = value;
        reject(bad,32);
    }
    bad = code;
    bad[6] = 0xbea22480;
    bad.insert(bad.begin()+15,{code[12],code[13]});
    bad.insert(bad.begin()+6,{0xbe800381u | (dst<<16),0xbe800382u | ((dst+1)<<16)});
    const auto bypass = lower(bad);
    check(bypass.reads.size() == 1 && bypass.source.contains("r68 = 1u;") &&
          bypass.source.contains("r72 = 2u;"));

    bad = code;
    bad.insert(bad.begin()+11,{0xf4200b00,0xfa000010}); // another issue shares the drain
    bad[7] += 2;
    reject(bad,32);
    bad = code;
    bad.insert(bad.begin()+10,{0xbf800000}); // unverified intervening operation
    ++bad[7];
    reject(bad,32);
    bad = code;
    bad[10] = code[13]; // pending high word
    reject(bad,40);
    bad = code;
    bad[4] = 0xbe830380; // clobber descriptor word three
    reject(bad,32);
    bad = code;
    bad[2] |= 0x100; // the skipped drain cannot retire the owner
    reject(bad,32);
    bad = code;
    bad.insert(bad.begin()+15,code[12]); // no conditional scalar escapes
    reject(bad,60);
}

int main() {
    exercise(false);
    exercise(true);
}
