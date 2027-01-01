#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("sparse quad mismatch at line " + std::to_string(site.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned pc, std::string_view reason) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        if (!message.contains("at byte " + std::to_string(pc)) || !message.contains(reason)) throw;
        return;
    }
    throw std::runtime_error("accepted unsafe sparse descriptor");
}

static auto bytes(const auto& data) {
    return std::span(reinterpret_cast<const uint8_t*>(data.data()),sizeof(data));
}

int main() {
    constexpr Word wait = 0xbf8cc07f;
    constexpr auto unknown = "unproven pixel scalar read path";
    // Both paths issue the final descriptor. Only the nonempty wave needs
    // [16,24) from its buffer. The exact common [24,28) upload misses it.
    const Code varying{
        0x7e000204,0x7c0800f2,0xbe98246a,0xbf880007,
        0xf408080e,0xfa000020,wait,        // s32:35 from s28:29
        0xf4240910,0xfa000010,wait,        // s36:37
        0x7e000225,0xbefe0418,             // v0 = s37, restore
        0xf408080e,0xfa000020,wait,
        0xf4200a10,0xfa000018,wait,
        0x7e020228,0xf800180f,0x01000100,0xbf810000};
    reject(varying,16,unknown);
    auto bad = varying;
    bad[13] += 16; // a different common table entry
    reject(bad,16,unknown);

    // An earlier exact descriptor and a direct restore permit the local
    // reload alone. Neither the descriptor nor a later word owns the pair.
    auto prior = varying;
    prior.insert(prior.begin(),{0xf4080c0e,0xfa000020,wait});
    reject(prior,40,unknown);
    auto local = prior;
    local.erase(local.begin()+10,local.begin()+13);
    local[6] = 0xbf880004;
    local[10] = 0x7e000223;
    const auto joined = lower(local);
    check(joined.reads.size() == 4 && joined.reads[0].slot == joined.reads[1].slot);
    check(joined.source.contains("r40 = b28[3]") && joined.source.contains("? r40 : r12"));
    bad = local;
    bad.insert(bad.begin()+5,0xbe9d0380); // clobber s29
    reject(bad,32,unknown);

    // Split into complementary EXEC arms. Test both placements of the
    // reload, including a common scalar instruction before the restore.
    auto first = prior;
    first.insert(first.begin()+14,{0x8afe7e18,0xbf880001,0x7e000281});
    reject(first,28,unknown);
    auto second = prior;
    second[6] = 0x8afe7e18;
    second.insert(second.begin()+7,0xbf880007);
    second.insert(second.begin()+15,{0xf4080d0e,0xfa000020});
    reject(second,32,unknown);

    auto live = varying;
    live[2] = 0xbe98247e;
    auto skip = varying;
    skip[2] = 0xbe982480;
    const auto on = lower(live);
    const auto off = lower(skip);
    check(on.reads.size() == 4 && off.reads.size() == 2);
    check(on.reads[0].slot == on.reads[2].slot && on.reads[1].parent == 0 &&
          on.reads[3].parent == 2 && on.reads[1].slot != on.reads[3].slot);
    check(on.source.contains("r40 = b0[1]") && !off.source.contains("r40 ="));
    check(on.source.contains("uint4(r40, r72, r40, r72)") &&
          off.source.contains("uint4(r0, r72, r0, r72)"));
    bad = live;
    bad[6] |= 0x100;
    reject(bad,28,"scalar dataflow");
    bad = live;
    bad[9] |= 0x100;
    reject(bad,40,"scalar dataflow");

    std::array<Word,30> users{};
    users[28] = 0x1000;
    const std::array<Word,4> descriptor{0x2000,16u<<16,2,0x4dfac};
    const std::array<Word,2> pair{3,4};
    const std::array<Word,1> common{5};
    Snapshot memory[]{{0x1020,bytes(descriptor)},{0x2018,bytes(common)},{0x2010,bytes(pair)}};
    check(archive_graphics::bind(off.reads,users,std::span(memory).first(2)).size() == 2);
    check(archive_graphics::bind(on.reads,users,memory).size() == 3);
    for (unsigned index : {0u,2u}) {
        const auto full = memory[index].data;
        memory[index].data = full.first(full.size()-1);
        try {
            archive_graphics::bind(on.reads,users,memory);
            throw std::runtime_error("accepted truncated snapshot");
        } catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); }
        memory[index].data = full;
    }
}
