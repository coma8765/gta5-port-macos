#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("EXEC polarity mismatch at line " + std::to_string(site.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned pc, std::string_view reason = {}) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        std::string_view message(e.what());
        if (!message.contains("at byte " + std::to_string(pc)) || !message.contains(reason)) throw;
        return;
    }
    throw std::runtime_error("accepted unsafe EXEC arm");
}

static auto bytes(const auto& data) {
    return std::span(reinterpret_cast<const uint8_t*>(data.data()),sizeof(data));
}

static void exercise(bool inverse) {
    constexpr Word wait = 0xbf8cc07f;
    const Word save = inverse ? 0xbeea3700 : 0xbeea2400;
    // Two adjacent table entries. Keep distinct old values for all three output registers.
    const Code mixed{
        0xf4080806,0xfa000000,wait,       // s32:35 from s12:13
        0xf4280910,0xfa000030,wait,       // first descriptor's [48,64)
        0x7e000224,0x7e020225,0x7e040226,
        0x7c0806f2,save|0x6a,0xbf880009, // VCC consumed before save to VCC
        0xf4080006,0xfa000010,wait,       // s0:3 from next entry
        0xf4280100,0xfa000020,wait,       // second descriptor's [32,48)
        0x7e000204,0x7e020205,0x7e040206,
        0xbefe046a,0xf800180f,0x02020100,0xbf810000};
    constexpr auto unknown = "unproven pixel scalar read path";
    reject(mixed,48,unknown);
    auto full = mixed, empty = mixed;
    full[10] = save | (inverse ? 0x80 : 0x7e);
    empty[10] = save | (inverse ? 0x7e : 0x80);
    const auto live = lower(full), skip = lower(empty);
    auto local = mixed;
    local.erase(local.begin()+12,local.begin()+18);
    local[11] -= 6;
    // Isolate lane merging from the wave decision. The saved pair aliases
    // the compare, so using the new VCC instead would lose the predicate.
    const auto joined = lower(local);
    check(joined.position && joined.source.contains("position.y"));
    for (unsigned n = 0; n < 3; ++n) {
        check(joined.source.contains("join60_" + std::to_string(n) + " = " +
              (inverse ? "!p36" : "p36") + " ? r" + std::to_string(48+4*n) +
              " : r" + std::to_string(24+4*n) + ";"));
    }
    check(joined.source.contains("uint4(join60_0, join60_1, join60_2, join60_2)"));
    check(skip.source.contains("uint4(r24, r28, r32, r32)"));
    check(live.source.contains("uint4(r72, r76, r80, r80)"));
    check(skip.reads.size() == 2 && live.reads.size() == 4);
    const auto& parent = live.reads[2];
    const auto& child = live.reads[3];
    check(parent.raw && parent.sgpr == 12 && parent.offset == 16 && parent.bytes == 16 &&
          parent.slot != live.reads[0].slot && parent.parent == -1);
    check(child.parent == 2 && child.offset == 32 && child.bytes == 16 &&
          child.slot != live.reads[1].slot);

    // Even an identical parent does not authorize a different indirect range.
    auto same = mixed;
    same[13] = same[1];
    reject(same,inverse ? 48 : 60,unknown);
    // Also take a separate compare pair (s26:27) while saving to VCC.
    auto separate = [&](Code code) {
        code[9] = 0x7c0206f9;
        code[10] = save | 26;
        code.insert(code.begin()+10,0x06869a80);
        return code;
    };
    reject(separate(mixed),52,unknown);
    check(lower(separate(local)).source.contains(inverse ?
          "join64_0 = !p36 ? r52 : r24;" : "join64_0 = p36 ? r52 : r24;"));

    auto bad = full;
    bad.insert(bad.begin()+10,0xbe8d0380); // replace the high pointer word
    reject(bad,52);
    bad = full;
    bad[21] = 0xbefe0418; // restore from the wrong pair
    reject(bad,44);
    bad = empty;
    ++bad[11]; // skip the restore
    reject(bad,44);
    bad = full;
    bad[18] = 0xbeea0380; // overwrite saved coverage before restore
    reject(bad,72);
    bad = full;
    bad[14] |= 0x100;
    reject(bad,60,"scalar dataflow");
    bad = full;
    bad[17] |= 0x100;
    reject(bad,72,"scalar dataflow");
    bad = full;
    bad.insert(bad.begin()+15,0xbe820380); // stale descriptor word
    ++bad[11];
    reject(bad,64,"scalar dataflow");

    // A common table load may precede the restore. Neither arm can
    // borrow its later drain to satisfy an earlier dependency.
    auto common = mixed;
    common.insert(common.begin()+21,{0xf4080a06,0xfa000000});
    common.insert(common.begin()+24,wait);
    reject(common,48,unknown);
    common[10] = empty[10];
    check(lower(common).reads.size() == 3);
    common[10] = full[10];
    check(lower(common).reads.size() == 5);
    common[17] |= 0x100;
    reject(common,72,"scalar dataflow");

    std::array<Word,14> users{};
    users[12] = 0x1000;
    const std::array<Word,4> first{0x2000,16u<<16,4,0x4dfac}, before{1,2,3,4};
    std::array<Word,4> second{0x3000,16u<<16,3,0x4dfac};
    const std::array<Word,4> payload{5,6,7,8};
    Snapshot memory[]{{0x1000,bytes(first)},{0x2030,bytes(before)},
                      {0x1010,bytes(second)},{0x3020,bytes(payload)}};
    check(archive_graphics::bind(skip.reads,users,std::span(memory).first(2)).size() == 2);
    const auto bound = archive_graphics::bind(live.reads,users,memory);
    const auto it = std::ranges::find(bound,child.slot,&Bound::slot);
    check(it != bound.end() && it->data.data() == bytes(payload).data() && it->data.size() == 16);
    auto invalid = [&](unsigned count, std::string_view why) {
        try { archive_graphics::bind(live.reads,users,std::span(memory).first(count)); }
        catch (const Error& e) { check(e.reason == why); return; }
        throw std::runtime_error("accepted incomplete descriptor chain");
    };
    invalid(2,"missing_range");
    invalid(3,"missing_range");
    --second[2];
    invalid(4,"buffer_bounds");
    ++second[2];
    second[0] = 0x4000; // no stale child from the previous request
    invalid(4,"missing_range");
}

int main() {
    exercise(false);
    exercise(true);
}
