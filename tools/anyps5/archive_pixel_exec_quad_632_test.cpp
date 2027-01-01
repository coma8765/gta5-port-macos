#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

namespace {
using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;
void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("EXEC quad mismatch at line " + std::to_string(at.line()));
}
auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}
void reject(const Code& code, unsigned pc) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view msg(e.what());
        const auto where = "at byte " + std::to_string(pc);
        if (msg.ends_with(where) || msg.contains(where + " ")) return;
        throw;
    }
    throw std::runtime_error("accepted unsafe quad");
}
}

int main() {
    constexpr Word wait = 0xbf8cc07f;
    // s8:11 owns a four-byte prefix before the branch. The mandatory
    // reload extends it to exactly [0,48) on both outcomes.
    const Code code{
        0xf4200a04,0xfa000000,wait,0x7e000280,0x7e020280,
        0x7d840480,0xbea2246a,0xbf88000a,
        0x7c020300,0xf4280004,0xfa000020,
        0x020000ff,0x3f800000,wait,
        0x7e000200,0x7e020201,0x7e040202,0x7e060203,
        0xbefe0422,0xf4280004,0xfa000020,wait,
        0xf800180f,0x01000100,0xbf810000};
    const auto stage = lower(code);
    check(stage.reads.size() == 2 && stage.reads.front().slot == 8 &&
          stage.reads.back().slot == 8 && stage.reads.back().bytes == 16);
    for (unsigned n = 0; n < 4; ++n) {
        const auto value = "p36_" + std::to_string(n);
        check(stage.source.contains(value + " = p20 ? b8[" + std::to_string(8+n) + "] : 0u;"));
        check(stage.source.contains("r" + std::to_string(56+4*n) + " = " + value + ";"));
    }
    check(stage.source.contains("join72_0 = p20 ? r56 : r12;") &&
          stage.source.contains("join72_1 = p20 ? r60 : r16;"));

    std::array<Word,12> users{};
    users[8] = 0x1000;
    users[9] = 16u<<16;
    users[10] = 3;
    users[11] = 0x4dfac;
    uint8_t data[48]{};
    auto bind_bytes = [&](unsigned count) {
        Snapshot memory[]{{0x1000,{data,count}}};
        return archive_graphics::bind(stage.reads,users,memory);
    };
    check(bind_bytes(48).front().data.size() == 48);
    try { bind_bytes(47); check(false); }
    catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); }

    auto later = code;
    later[20] += 32;
    check(lower(later).reads.back().offset == 64);
    // A raw request takes the default slot. The quad must follow the
    // direct prefix's allocated slot, even when it differs from s8.
    auto alias = code;
    alias.insert(alias.begin(),{0xf4000b04,0xfa000000,wait});
    const auto moved = lower(alias);
    check(moved.reads.size() == 3 && moved.reads[0].raw && moved.reads[0].slot == 8 &&
          moved.reads[1].slot != 8 && moved.reads[1].slot == moved.reads[2].slot &&
          moved.source.contains(" ? b" + std::to_string(moved.reads[1].slot) + "[11] : 0u;"));

    auto early = code;
    early[11] = 0x7e000200;
    early[12] = 0x7e020201;
    reject(early,36);
    for (auto [index,word] : std::initializer_list<std::pair<unsigned,Word>>{
        {0,0xf4200a06}, // no existing slot for this root
        {9,0xf4280006}, {10,0xfa000021}, // different root or misaligned
        {13,wait|0x100}, {13,0xbf8c3f70},
        {18,0xbefe0420}, // wrong saved mask
        {19,0xf4280006}, {19,0xf4280104}, // wrong owner root or destination
        {19,0xf4200004}, {20,0xfa00001c}}) { // shorter ownership
        auto bad = code;
        bad[index] = word;
        reject(bad,index == 18 ? 28 : 36);
    }
    auto stale = code;
    stale.insert(stale.begin()+14,0xbe880380); // replace descriptor before restore
    ++stale[7];
    reject(stale,80);
    auto missing = code;
    missing.erase(missing.begin()+19,missing.begin()+22);
    reject(missing,36);
}
