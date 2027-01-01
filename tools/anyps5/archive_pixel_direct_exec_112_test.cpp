#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("EXEC prefix control at line " + std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned pc) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const auto where = "at byte " + std::to_string(pc);
        const std::string_view message(e.what());
        if (!message.ends_with(where) && !message.contains(where+" ")) throw;
        return;
    }
    throw std::runtime_error("accepted unsafe complementary prefix");
}

int main() {
    constexpr Word wait = 0xbf8cc07f, load = 0xf4201a80;
    // The initial slot covers only [0,4). After restore the disjoint
    // arms both require [0,16), so the earlier +8 word is safe.
    const Code code{
        0xf4200a00,0xfa000000,wait,0x7e000280,0x7e020280,
        0x7d840480,0xbea2246a,0xbf880004,
        load,0xfa000008,wait,0x7e00026a,0xbefe0422,
        0x7c080080,0xbea2246a,0xbf880004,
        load,0xfa00000c,wait,0x7e02026a,
        0x8afe7e22,0xbf880004,load,0xfa00000c,wait,0x7e02026a,
        0xbefe0422,0xf800180f,0x01000100,0xbf810000};
    const auto stage = lower(code);
    check(stage.reads.size() == 2 && stage.reads[1].prefix() && stage.reads[1].offset == 12 &&
          stage.reads[1].bytes == 4 && stage.reads[1].slot == stage.reads[0].slot);
    check(stage.source.contains("p32 = p20 ? b0[2] : 0u;") &&
          stage.source.contains("join48_0 = p20 ? r44 : r12;") &&
          stage.source.contains("p64 = p52 ? b0[3] : 0u;") &&
          stage.source.contains("p88 = !p52 ? b0[3] : 0u;") &&
          stage.source.contains("join104_1 = !p52 ? r100 : r76;"));
    auto quad = code;
    quad.insert(quad.begin()+27,0xbefe0424);
    quad.insert(quad.begin()+3,{0xbea4047e,0xbefe0a7e});
    check(lower(quad).source.contains("join56_0 = p28 ? r52 : r20;"));
    Word users[]{0x2000,16u<<16,1,0x4dfac};
    uint8_t data[16]{};
    auto bind_bytes = [&](unsigned count) {
        Snapshot memory[]{{0x2000,{data,count}}};
        return archive_graphics::bind(stage.reads,users,memory);
    };
    check(bind_bytes(16).front().data.size() == 16);
    try { bind_bytes(15); check(false); }
    catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); }

    // The intersection covers the first word, never the longer tail.
    auto split = code;
    split[23] += 4;
    reject(split,88);
    split[1] = 0xfa000010; // independent mandatory prefix now covers both
    const auto full = lower(split);
    check(full.reads.size() == 1 && full.source.contains("p88 = !p52 ? b0[4] : 0u;"));
    split = code;
    split[17] += 4;
    reject(split,64);

    for (auto [index,value] : std::initializer_list<std::pair<unsigned,Word>>{
        {2,wait | 0x100}, {0,0xf4200a02}, {9,0xfa000010}, // no slot or earlier word past common end
        {10,wait | 0x100}, {10,0x7e00026a}, // partial wait or RAW
        {13,0x7e000280}, {14,0xbe80246a}, // missing comparison or save aliases descriptor
        {15,0xbf880003}, {20,0x8afe7e20}, {21,0xbf880003}, {26,0xbefe0420},
        {16,load | 2u}, {22,load | 2u}, // different entry descriptor
        {17,0xfa000004}, {23,0xfa000004}, // only one arm covers the initial word
        {18,wait | 0x100}, {24,wait | 0x100}, {25,0x7e02026b}}) {
        auto bad = code;
        bad[index] = value;
        reject(bad,32);
    }
    auto bad = code;
    bad.insert(bad.begin()+3,{0xf4080002,0xfa000000,wait});
    reject(bad,44); // descriptor reloaded from a table
    bad = code;
    bad.insert(bad.begin()+27,0x7e00026a);
    reject(bad,108); // VCC cannot escape the join
    return 0;
}
