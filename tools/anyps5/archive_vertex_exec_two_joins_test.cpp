#include "archive_vertex.hpp"
#include <source_location>

using namespace archive_graphics;
using Code = std::vector<uint32_t>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("EXEC join mismatch at " + std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned index) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        if (std::string_view(e.what()).contains("at byte " + std::to_string(4*index) + " ")) return;
        throw;
    }
    throw std::runtime_error("accepted unsafe EXEC join");
}

int main() {
    constexpr uint32_t drain = 0xbf8cc07f;
    // Generated primitive routing, then a mandatory prefix through s28.
    // Each side writes v5 from a distinct component of the same block.
    const Code flat{
        0x8714ff03,255,0x9395ff03,0x80008,0x8f168c15,0x887c1416,0xbf900009,
        0x819615c0,0x90fe16c1,0xf8000941,0,0xbf8cff0f,0x819614c0,0x90fe16c1,
        0xf420090e,0xfa00003c,drain,0x7c020a80,
        0xbe90246a,0xbf880004,             // save s16:17
        0xf430000e,0xfa000000,drain,0x7e0a020e,
        0x8afe7e10,0xbf880004,             // saved EXEC & ~EXEC
        0xf430000e,0xfa000000,drain,0x7e0a020d,
        0xbefe0410,0xf80008cf,0x08050805,0xbf810000};
    const auto stage = lower(flat);
    check(stage.reads.size() == 1 && stage.reads[0].sgpr == 20 &&
          stage.reads[0].offset == 60 && stage.reads[0].bytes == 4);
    check(stage.source.contains(" ? b20[14] : 0u") && stage.source.contains(" ? b20[13] : 0u"));
    for (bool first : {false,true}) {
        auto selected = flat;
        selected[18] = first ? 0xbe90247e : 0xbe902480; // EXEC or zero
        selected[first ? 26 : 20] ^= 2; // only the skipped arm lacks its descriptor
        const auto one = lower(selected);
        check(one.reads.size() == 2 && one.reads.back().sgpr == 20);
        check(one.source.contains(first ? "b20[14]" : "b20[13]"));
        check(!one.source.contains(first ? "b20[13]" : "b20[14]"));
    }
    for (unsigned arm : {20u,26u}) {
        auto bad = flat;
        bad[arm+2] |= 0x100; // each arm must retire its own words
        reject(bad,arm+3);
        bad = flat;
        bad[arm] ^= 2; // unrelated descriptor
        reject(bad,arm);
    }
    auto bad = flat;
    bad[15] -= 4;
    reject(bad,20);
    for (unsigned n : {24u,30u}) {
        bad = flat;
        bad[n] ^= 2;
        reject(bad,19);
    }
    // The inner in-place save snapshots the incoming live subset into
    // VCC. It must not be confused with the outer s16:17 restore.
    auto nested = flat;
    nested[19] += 7;
    nested.insert(nested.begin()+20,{
        0x7e1a0305,0x7e020308,0x7e120305,
        0xbeea246a,0xbf880001,0x7e060305,0xbefe046a});
    reject(nested,19);
    bad = nested;
    bad[26] = 0xbefe0410;
    reject(bad,19);
    bad = nested;
    bad[22] = 0x7c020a81; // replace the predicate before the inner save
    reject(bad,19);
    bad = flat;
    bad[19] += 3;
    bad.insert(bad.begin()+20,{0xe0042000,0x80000405,0xbf8c3f70});
    reject(bad,19); // conditional indexed XY cannot introduce a view

    // Independent CPU mask check including partial waves and empty arms.
    for (unsigned entry = 0; entry < 16; ++entry)
        for (unsigned vote = 0; vote < 16; ++vote) {
            const auto first = entry & vote;
            const auto saved_vcc = first;
            const auto inner = first & vote;
            check(inner == first);
            const auto second = entry & ~saved_vcc;
            check((first | second) == entry && !(first & second));
        }
}
