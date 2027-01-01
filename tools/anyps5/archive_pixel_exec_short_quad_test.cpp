#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("short quad mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, std::string_view why) {
    try { lower(code); }
    catch (const std::runtime_error& error) {
        if (!std::string_view(error.what()).contains(why)) throw;
        return;
    }
    throw std::runtime_error("accepted unsafe short quad");
}

static auto bytes(const auto& words) {
    return std::span(reinterpret_cast<const uint8_t*>(words.data()),sizeof(words));
}

int main() {
    constexpr Word wait = 0xbf8cc07f;
    // The earlier descriptor and its exact [64,80) child are mandatory.
    // An isolated reload can reuse that slot under a varying mask.
    const Code local{
        0xf4080a0e,0xfa000050,wait,      // s40:43 from s28:29
        0xf4280814,0xfa000040,wait,      // s32:35
        0x7e000223,0x7e020280,0x7c0800f2,
        0xbea6246a,0xbf880004,           // save s38:39, skip to restore
        0xf408060e,0xfa000050,wait,      // s24:27
        0x7e000218,0xbefe0426,
        0xf800180f,0x01000100,0xbf810000};
    const auto reused = lower(local);
    check(reused.reads.size() == 3 && reused.reads[0].slot == reused.reads[2].slot);
    auto bad = local;
    bad[12] -= 16; // adjacent table bytes have no owner
    reject(bad,"unproven pixel scalar read path at byte 44");
    bad = local;
    bad[13] |= 0x100; // partial LGKM wait
    reject(bad,"unproven pixel scalar read path at byte 44");
    bad = local;
    bad.insert(bad.begin()+16,0x7e000218); // arm-local s24 escapes restore
    reject(bad,"at byte 64");

    // Neither the child below the mandatory range nor an independent
    // second table entry becomes mandatory by sharing a pointer or wait.
    auto pair = local;
    pair.insert(pair.begin()+14,{0xf424060c,0xfa000010,wait});
    pair[10] += 3;
    reject(pair,"unproven pixel scalar read path at byte 56");
    pair.insert(pair.begin()+13,{0xf408000e,0xfa000020});
    pair.insert(pair.begin()+20,0x7e020200);
    pair[10] += 3;
    reject(pair,"unproven pixel scalar read path at byte 44");
    auto skip = pair;
    skip[9] = 0xbea62480;
    auto active = pair;
    active[9] = 0xbea6247e;
    const auto off = lower(skip);
    const auto on = lower(active);
    check(off.reads.size() == 2 && on.reads.size() == 5);
    check(on.reads[2].slot == on.reads[0].slot && on.reads[3].offset == 32 &&
          on.reads[4].parent == 2 && on.reads[4].offset == 16 && on.reads[4].bytes == 8);
    bad = active;
    bad[15] |= 0x100;
    reject(bad,"at byte 64");
    bad = active;
    bad[18] |= 0x100;
    reject(bad,"at byte 76");

    std::array<Word,30> users{};
    users[28] = 0x1000;
    const std::array<Word,4> descriptor{0x2000,16u<<16,5,0x4dfac}, prior{1,2,3,4}, entry{5,6,7,8};
    const std::array<Word,2> child{9,10};
    Snapshot memory[]{{0x1050,bytes(descriptor)},{0x2040,bytes(prior)},
                      {0x1020,bytes(entry)},{0x2010,bytes(child)}};
    const auto required = std::span(memory).first(2);
    check(archive_graphics::bind(off.reads,users,required).size() == 2);
    check(archive_graphics::bind(reused.reads,users,required).size() == 2);
    check(archive_graphics::bind(on.reads,users,memory).size() == 4);
    for (unsigned index : {2u,3u}) {
        const auto full = memory[index];
        memory[index].data = full.data.first(full.data.size()-4);
        try {
            archive_graphics::bind(on.reads,users,memory);
            throw std::runtime_error("accepted incomplete arm binding");
        } catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); }
        memory[index] = full;
    }
}
