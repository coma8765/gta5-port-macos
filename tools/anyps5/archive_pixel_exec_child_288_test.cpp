#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("guarded child mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned pc, std::string_view reason) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        const auto where = " at byte " + std::to_string(pc);
        if (message.starts_with(reason) && (message.ends_with(where) || message.contains(where+" "))) return;
        throw;
    }
    throw std::runtime_error("accepted an unproven child");
}

int main() {
    constexpr Word wait = 0xbf8cc07f, nop = 0xbf800000;
    constexpr auto unknown = "unproven pixel scalar read path";
    constexpr auto pending = "unsupported pixel scalar dataflow";
    // Both pairs of the original s32:35 descriptor become mask values.
    // NOR combines the second mask with VCC. Only fallthrough reloads
    // s84:87, converts v2 and issues the two independent child reads.
    const Code guarded{
        0xf408080e,0xfa0000a0,wait,0xf4240910,0xfa000838,wait,
        0x7e000224,0x7e020225,0x7e040281,
        0x7d8400f9,0x0686a084,0x7d8402f9,0x0686a280,
        0x7c0600f2,0x8dea226a,0xbede246a,0xbf88000c,
        0xf408150e,0xfa0000a0,0x7e020f02,wait,
        0xf4201aea,0xfa0008f4,0xf42c002a,0xfa000410,
        wait,0x936a836b,0x7e00026a,0x7e020207,
        0xbefe045e,0xf800180f,0x01000100,0xbf810000};
    // Remove the children while preserving the branch, conversion and
    // reload. Both old vector values must survive on the bypass edge.
    auto local = guarded;
    std::fill(local.begin()+21,local.begin()+29,nop);
    local[27] = 0x7e000254;
    const auto joined = lower(local);
    check(joined.reads.size() == 3 && joined.reads[0].slot == joined.reads[2].slot &&
          joined.source.contains("p56 = !(p52 || p44)") &&
          joined.source.contains("join116_0 = p56 ? r108 : r24;") &&
          joined.source.contains("join116_1 = p56 ? r76 : r28;"));
    reject(guarded,84,unknown);
    auto eight_only = guarded;
    eight_only[21] = eight_only[22] = eight_only[26] = eight_only[27] = nop;
    reject(eight_only,92,unknown);

    auto empty = guarded;
    empty[15] = 0xbede2480;
    const auto skipped = lower(empty);
    check(skipped.reads.size() == 2 && skipped.reads[1].parent == 0 &&
          skipped.reads[1].offset == 2104 && skipped.reads[1].bytes == 8);
    auto full = guarded;
    full[15] = 0xbede247e;
    const auto active = lower(full);
    const auto& reads = active.reads;
    check(reads.size() == 5 && reads[0].raw && reads[0].sgpr == 28 &&
          reads[0].offset == 160 && reads[0].bytes == 16 && reads[2].slot == reads[0].slot);
    check(reads[3].parent == 2 && reads[3].offset == 2292 && reads[3].bytes == 4 &&
          reads[4].parent == 2 && reads[4].offset == 1040 && reads[4].bytes == 32 &&
          reads[3].slot != reads[4].slot && !reads[3].prefix() && !reads[4].prefix());
    const auto buffer = [&](unsigned n) { return "b" + std::to_string(reads[n].slot); };
    check(active.source.contains("s104 = " + buffer(3) + "[0] * 3u") &&
          active.source.contains("r112 = " + buffer(4) + "[7]") &&
          !skipped.source.contains("s104 =") && !skipped.source.contains("r112 ="));
    auto bad = guarded;
    bad[16] -= 1; // bypass no longer targets the saved EXEC restore
    reject(bad,64,"unsupported pixel operation");
    bad = full;
    bad[21] = 0xf4201a90; // s32:35 now hold masks
    reject(bad,84,pending);
    for (unsigned n = 0; n < 4; ++n) {
        bad = full;
        bad[19] = 0xbe800380 | ((84+n)<<16); // pending descriptor clobber
        reject(bad,76,pending);
    }
    bad = full;
    bad[25] |= 0x100;
    reject(bad,104,pending);
    eight_only[15] = full[15];
    check(lower(eight_only).reads.size() == 4);
    eight_only[25] |= 0x100;
    reject(eight_only,112,pending);

    // Change only the child owner on the active path. A same-sized
    // descriptor at the next table entry needs its own binding, even
    // when all the offsets match the old allocation.
    auto other = full;
    other[18] += 16;
    const auto changed = lower(other);
    check(changed.reads.size() == 5 && changed.reads[2].slot != changed.reads[0].slot &&
          changed.reads[3].parent == 2 && changed.reads[4].parent == 2);
    other[15] = guarded[15];
    reject(other,68,unknown);

    auto bytes = [](const auto& data) {
        return std::span(reinterpret_cast<const uint8_t*>(data.data()),sizeof(data));
    };
    std::array<Word,30> users{};
    users[28] = 0x1000;
    std::array<Word,4> first{0x3000,16u<<16,144,0x4dfac}, second{0x5000,16u<<16,144,0x4dfac};
    std::array<uint8_t,8> prior{};
    std::array<uint8_t,4> word{11}, replacement{22};
    std::array<uint8_t,32> eight{33}, next_eight{44};
    std::vector<Snapshot> memory{{0x10a0,bytes(first)},{0x3000+2104,prior}};
    auto resolve = [&](const auto& stage) {
        return archive_graphics::bind(stage.reads,users,memory);
    };
    auto missing = [&](const auto& stage, std::string_view reason = "missing_range") {
        try { resolve(stage); }
        catch (const Error& e) { check(e.reason == reason); return; }
        throw std::runtime_error("accepted an incomplete child binding");
    };
    auto verify = [&](const auto& stage, unsigned index, const auto& data) {
        const auto bound = resolve(stage);
        const auto view = std::ranges::find(bound,stage.reads[index].slot,&Bound::slot);
        check(view != bound.end() && view->data.data() == data.data() && view->data.size() == data.size());
    };
    verify(skipped,1,prior);
    missing(active);
    memory.push_back({0x3000+2292,word});
    missing(active);
    memory.push_back({0x3000+1040,eight});
    verify(active,3,word);
    verify(active,4,eight);
    for (auto& range : std::span(memory).subspan(2)) {
        const auto saved = range.data;
        range.data = saved.first(saved.size()-1);
        missing(active);
        verify(skipped,1,prior);
        range.data = saved;
    }
    first[2] = 143; // enough for the prior pair but not the guarded word
    missing(active,"buffer_bounds");
    verify(skipped,1,prior);
    first[2] = 144;
    memory.push_back({0x10b0,bytes(second)});
    missing(changed);
    memory.push_back({0x5000+1040,next_eight});
    missing(changed);
    memory.push_back({0x5000+2292,replacement});
    verify(changed,3,replacement);
    verify(changed,4,next_eight);
    verify(changed,1,prior);
}
