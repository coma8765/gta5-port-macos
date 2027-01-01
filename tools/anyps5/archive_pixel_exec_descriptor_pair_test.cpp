#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("descriptor pair mismatch at line " + std::to_string(site.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned pc, std::string_view reason = {}) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        if (!message.contains("at byte " + std::to_string(pc)) || !message.contains(reason)) throw;
        return;
    }
    throw std::runtime_error("accepted unsafe descriptor pair");
}

static auto bytes(const auto& data) {
    return std::span(reinterpret_cast<const uint8_t*>(data.data()),sizeof(data));
}

int main() {
    constexpr Word wait = 0xbf8cc07f;
    // Consume the earlier VCC pair in reverse order before replacing it
    // with a comparison. The branch targets the exact saved EXEC restore.
    const Code varying{
        0xf4080800,0xfa000000,wait,           // s32:35 from s0:1
        0xf4241a90,0xfa000008,wait,           // VCC from [8,16)
        0x7e02026b,0x7e00026a,0x7c080080,     // v1 = hi, v0 = lo, compare
        0xbe98246a,0xbf880009,0x7e040280,     // save s24:25, EXECZ, v2 = 0
        0xf4080a00,0xfa000000,wait,           // reload s40:43
        0xf4241a94,0xfa000020,wait,           // VCC from [32,40)
        0x1000006a,0x1002026b,0xbefe0418,     // multiply by lo, hi, restore
        0xf800180f,0x01000100,0xbf810000};
    constexpr auto unknown = "unproven pixel scalar read path";
    reject(varying,60,unknown);
    // A higher mandatory word through the same descriptor establishes
    // bounds, but its exact upload does not include either lower word.
    auto single = varying;
    single[3] = 0xf4201a90;
    single[4] = 0xfa00004c;
    single[6] = 0x7e020280;
    single[7] = 0x7e000280;
    single[16] = 0xfa000010;
    single.erase(single.begin()+8);
    single.insert(single.begin()+8,{0x7c16d4f9,0x86060000}); // v0 !> VCC_LO
    reject(single,64,unknown);
    single[10] = 0xbe982480;
    const auto bypass = lower(single);
    check(bypass.reads.size() == 2 && bypass.reads[1].offset == 76 && bypass.reads[1].bytes == 4);
    single[10] = 0xbe98247e;
    const auto fallthrough = lower(single);
    check(fallthrough.reads.size() == 4 && fallthrough.reads[3].offset == 16 &&
          fallthrough.reads[3].slot != fallthrough.reads[1].slot);

    auto bad = varying;
    bad[13] += 16; // another descriptor
    reject(bad,48,unknown);
    bad = varying;
    bad[14] |= 0x100;
    reject(bad,48,unknown);
    bad = varying;
    bad[5] |= 0x100;
    reject(bad,24,"scalar dataflow");

    // With no child, the local descriptor alone can be used in the arm.
    // Neither its new words nor a stale value may escape through restore.
    auto local = varying;
    local.erase(local.begin()+15,local.begin()+20);
    local.insert(local.begin()+15,0x7e000228);
    local[10] = 0xbf880005;
    check(lower(local).reads.size() == 3);
    local.insert(local.begin()+17,0x7e000228);
    for (unsigned n = 0; n < 4; ++n) {
        local[17] = 0x7e000228+n;
        reject(local,68);
    }

    auto active = varying;
    active[9] = 0xbe98247e; // EXEC &= EXEC
    auto empty = varying;
    empty[9] = 0xbe982480; // EXEC &= 0
    const auto live = lower(active);
    const auto skipped = lower(empty);
    check(live.reads.size() == 4 && skipped.reads.size() == 2);
    check(live.reads[2].slot == live.reads[0].slot && live.reads[3].parent == 2 &&
          live.reads[3].offset == 32 && live.reads[3].bytes == 8 && live.reads[3].slot == 2);
    check(live.source.contains("r24 = b1[1]") && live.source.contains("r28 = b1[0]") &&
          live.source.contains("b2[0]") && live.source.contains("b2[1]"));
    check(!skipped.source.contains("b2["));
    bad = active;
    bad[14] |= 0x100; // stale descriptor
    reject(bad,60,"scalar dataflow");
    bad = active;
    bad[17] |= 0x100; // descriptor drain predates payload
    reject(bad,72,"scalar dataflow");
    bad[18] = 0x1000006b;
    reject(bad,72,"scalar dataflow");
    for (Word half : {106u,107u}) {
        bad = empty;
        bad.insert(bad.begin()+21,0x7e000200 | half);
        reject(bad,84); // bypass still has a mask, not scalar data
        bad[9] = active[9];
        check(lower(bad).source.contains(half == 106 ? "r84 = b2[0]" : "r84 = b2[1]"));
    }

    const Word users[]{0x1000,0};
    std::array<Word,4> descriptor{0x2000,16u<<16,3,0x4dfac};
    const std::array<Word,2> prior{1,2}, payload{3,4};
    Snapshot memory[]{{0x1000,bytes(descriptor)},{0x2008,bytes(prior)},{0x2020,bytes(payload)}};
    auto invalid = [&](std::string_view reason) {
        try { archive_graphics::bind(live.reads,users,memory); }
        catch (const Error& e) { check(e.reason == reason); return; }
        throw std::runtime_error("accepted missing pair data");
    };
    check(archive_graphics::bind(skipped.reads,users,std::span(memory).first(2)).size() == 2);
    const auto bound = archive_graphics::bind(live.reads,users,memory);
    check(bound.size() == 3 && bound[2].data.data() == bytes(payload).data() && bound[2].data.size() == 8);
    memory[2] = {0x2020,bytes(payload).first(4)};
    invalid("missing_range");
    memory[2] = {0x2024,bytes(payload).last(4)};
    invalid("missing_range");
    memory[2] = {0x2020,bytes(payload)};
    descriptor[2] = 2;
    invalid("buffer_bounds");
    descriptor[2] = 3;
    descriptor[0] = 0x3000;
    memory[1] = {0x3008,bytes(prior)};
    invalid("missing_range");
    memory[2] = {0x3020,bytes(payload)};
    check(archive_graphics::bind(live.reads,users,memory).size() == 3);
}
