#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("direct EXEC word mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned pc) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const auto where = "at byte " + std::to_string(pc);
        const std::string_view message = e.what();
        if (!message.ends_with(where) && !message.contains(where+" ")) throw;
        return;
    }
    throw std::runtime_error("accepted unsafe EXEC word");
}

int main() {
    constexpr Word wait = 0xbf8cc07f, lo = 0xf4201a80, hi = 0xf4201ac0;
    // The first load establishes a slot. Only the post-restore pair
    // extends it to [0,24). Two independent issues share the second drain.
    const Code code{
        0xf4200a00,0xfa000000,wait,0x7e000280,0x7e020280,
        0x7d840480,0xbea2246a,0xbf88000c,
        lo,0xfa000008,wait,0x7e00026a,
        hi,0xfa000014,0x7e080f00,lo,0xfa000010,wait,
        0x1e02d4f9,0x8686066b,0xbefe0422,
        0xf4240a00,0xfa000010,wait,0xf800180f,0x01000100,0xbf810000};
    const auto stage = lower(code);
    check(stage.reads.size() == 2 && stage.reads[0].slot == stage.reads[1].slot &&
          stage.reads[1].offset == 16 && stage.reads[1].bytes == 8);
    check(stage.source.contains("p32 = p20 ? b0[2] : 0u;") &&
          stage.source.contains("p48 = p20 ? b0[5] : 0u;") &&
          stage.source.contains("p60 = p20 ? b0[4] : 0u;") &&
          stage.source.contains("join80_0 = p20 ? r44 : r12;") &&
          stage.source.contains("join80_1 = p20 ? r72 : r16;"));
    Word users[]{0x2000,16u<<16,2,0x4dfac};
    uint8_t data[24]{};
    auto bind_bytes = [&](unsigned count) {
        Snapshot memory[]{{0x2000,{data,count}}};
        return archive_graphics::bind(stage.reads,users,memory);
    };
    check(bind_bytes(24).front().data.size() == 24);
    try { bind_bytes(23); check(false); }
    catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); }

    for (auto [index,value] : std::initializer_list<std::pair<unsigned,Word>>{
        {0,0xf4200a02}, // no prior slot for this root
        {7,0xbf88000a}, // skip lands before the restore
        {10,wait | 0x100}, {17,wait | 0x100},
        {14,0x7e080e6b}, // dependent conversion before the drain
        {15,hi}, // WAW
        {15,lo | 2u}, {16,0xfa000018}, // different descriptor or beyond prefix
        {21,0xf4200a00}, // late read ends four bytes short
        {21,0xf4240a02}}) {
        auto bad = code;
        bad[index] = value;
        reject(bad,index == 7 ? 28 : 32);
    }
    auto pending = code;
    pending[2] = wait | 0x100;
    reject(pending,32);
    auto no_slot = code;
    no_slot.erase(no_slot.begin()+21,no_slot.begin()+24);
    no_slot.erase(no_slot.begin(),no_slot.begin()+3);
    reject(no_slot,20);
    auto covered = code;
    covered[1] = 0xfa000014;
    covered.erase(covered.begin()+21,covered.begin()+24);
    check(lower(covered).reads.size() == 1);
    auto escape = code;
    escape.insert(escape.begin()+21,0x7e00026a);
    reject(escape,84);
    auto reload = code;
    reload.insert(reload.begin()+21,{0xf4080002,0xfa000000,wait}); // indirect late owner
    reject(reload,96);
    reload = code;
    reload.insert(reload.begin()+3,{0xf4080002,0xfa000000,wait}); // indirect arm
    reject(reload,44);
    auto nested = code;
    nested.insert(nested.begin()+21,0xbefe0424);
    nested.insert(nested.begin()+5,{0x7d840480,0xbea4246a,0xbf880010});
    reject(nested,44);
    auto skipped = code;
    skipped[6] = 0xbea22480;
    skipped[13] = 0xfa000100;
    check(lower(skipped).reads.size() == 2);
    auto active = code;
    active[6] = 0xbea2247e;
    check(lower(active).reads.size() == 5);

    // The first skip reaches ANDN2. The complementary skip reaches
    // restore. Neither lane group can use the other's scalar definition.
    const Code flip{
        0xf4200a00,0xfa000000,wait,0x7e000280,0x7e020280,
        0x7d840480,0xbea2246a,0xbf880008,
        lo,0xfa00000c,wait,0x7e00026a,lo,0xfa000004,wait,0x7e02026a,
        0x8afe7e22,0xbf880001,0x7e000281,0xbefe0422,
        0xf4200a00,0xfa00000c,wait,0xf800180f,0x01000100,0xbf810000};
    const auto other = lower(flip);
    check(other.source.contains("join76_0 = !p20 ? r72 : r44;") &&
          other.source.contains("join76_1 = !p20 ? r16 : r60;"));
    auto conditional = flip;
    conditional[17] = 0xbf880004;
    conditional.insert(conditional.begin()+19,{0xf4200a00,0xfa00000c,wait});
    conditional[24] = 0xfa000008; // only the complementary arm reaches +12
    reject(conditional,32);
    auto bad = flip;
    bad[18] = 0x7e00026a;
    reject(bad,72);
    return 0;
}
