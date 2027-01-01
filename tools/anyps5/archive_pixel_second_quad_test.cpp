#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ShaderRecompiler;
using Code = std::vector<uint32_t>;

static PixelStage translate(const Code& code) {
    return pixel_msl(RdnaInstructionDecoder{}.Decode(code),9);
}

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("second quad control at " + std::to_string(at.line()));
}

int main() {
    // A known SCC decision can skip the entire load, wait and four
    // consumers. Only the active version needs the descriptor at s6.
    constexpr uint32_t quad = 0xf4280403, wait = 0xbf8cc07f;
    Code known{0x7e000280,0x7e020280,0x7e040280,0x7e060280,
               0xbf078080,0xbf840007,quad,0xfa000020,wait,
               0x7e000210,0x7e020211,0x7e040212,0x7e060213,
               0xf800180f,0x03020100,0xbf810000};
    const auto skipped = translate(known);
    check(skipped.reads.empty());
    known[4] = 0xbf078180;
    const auto active = translate(known);
    check(active.reads.size() == 1 && active.reads[0].sgpr == 6 &&
          active.reads[0].offset == 32 && active.reads[0].bytes == 16);

    // The first descriptor owns the earlier pair and word. The second
    // descriptor is first used immediately after the product in v2.
    Code varying{
        0xf4200600,0xfa00001c,0xf4280500,0x08000000,wait,0xbefc030a,
        0xc8100000,0xc8110001,0xc8140100,0xc8150101,
        0x7c020880,0x8a886a7e,0xbf840017,0xbefe0408,
        0x7c020a80,0x8a886a08,0xbf840013,0xbefe0408,
        0xf4241a80,0xfa000004,wait,
        0x100408f9,0x1686266a,0x10060af9,0x1686266b,
        0x100a2ef9,0x868606f0,0x7e0c02f2,
        0xf4201a80,0xfa000014,wait,0xbf076a80,
        0x10040702,0xf800180f,0x06050302,0xbf810000,
        0xbefe0480,0xf8001c00,0,0xbf810000};
    check(translate(varying).reads.size() == 2);

    using namespace ps5::gpu;
    check(archive_graphics::bind(skipped.reads,{},{}).empty());
    std::array<Word,10> users{};
    users[6] = 0x1000;
    users[7] = 16u<<16;
    users[8] = 3;
    users[9] = 0x4dfac;
    const uint8_t data[48]{};
    const Snapshot memory[]{{0x1000,data}};
    const auto bound = archive_graphics::bind(active.reads,users,memory);
    check(bound.size() == 1 && bound.front().data.size() == 48);
    auto fails = [&](std::span<const Snapshot> snapshots, std::string_view reason) {
        try { (void)archive_graphics::bind(active.reads,users,snapshots); }
        catch (const Error& e) { check(reason == e.reason); return; }
        check(false);
    };
    const Snapshot truncated[]{{0x1000,std::span(data).first(47)}};
    fails(truncated,"missing_range");
    users[6] = 0x2000;
    fails(memory,"missing_range");
    users[6] = 0x1000;
    users[8] = 2;
    fails(memory,"buffer_bounds");

    // Check all four words, including the unused tail of a partial
    // consumer. A different or overwritten descriptor cannot own them.
    const auto program = RdnaInstructionDecoder{}.Decode(known);
    const auto* load = FindInstructionAtProgramCounter(program,24);
    check(load && load->dataDwordCount == 4);
    auto covered = [&](unsigned root, unsigned bytes, bool stale) {
        PixelStageBuilder owner;
        owner.reads.push_back({root,bytes-4,4});
        ScalarMemory sm(0);
        if (stale) sm.invalidate(7);
        PixelReadChoice choice;
        PixelPredicates pred;
        std::string body;
        try {
            choice.covered(*load,"keep",nullptr,pred,sm,owner,body,[](bool ok) {
                if (!ok) throw ScalarMemory::DataflowError();
            });
        } catch (const ScalarMemory::DataflowError&) { return false; }
        check(choice.waiting.size() == 4 && owner.reads.size() == 1 &&
              owner.reads.front().offset == bytes-4);
        return true;
    };
    check(covered(6,48,false));
    check(!covered(6,32,false)); // adjacent lower quad
    check(!covered(6,44,false)); // even three covered words are insufficient
    check(!covered(2,48,false));
    check(!covered(6,48,true));

    auto reject = [](const Code& bad, std::string_view reason) {
        try { (void)translate(bad); }
        catch (const std::runtime_error& e) {
            check(std::string_view(e.what()).contains(reason));
            return;
        }
        throw std::runtime_error("accepted unresolved quad");
    };
    known[8] = 0xbf8cc17f; // lgkmcnt(1) cannot release the four consumers
    reject(known,"scalar dataflow");

    // SCC0 after issue bypasses the first drain and use. The lower
    // quad and common drain precede a second use on either live edge.
    // Both terminal exits skip the entire suffix, including both loads.
    const Code suffix{quad,0xfa000020,0xbf840002,wait,0x7e040210,
                      0xf4280603,0xfa000010,wait,0x7e060211};
    varying[12] += suffix.size();
    varying[16] += suffix.size();
    varying.insert(varying.begin()+33,suffix.begin(),suffix.end());
    reject(varying,"unproven pixel scalar read path at byte 132");
    varying[39] = 0xfa000030; // even a larger live-only prefix is optional
    reject(varying,"unproven pixel scalar read path at byte 132");
}
