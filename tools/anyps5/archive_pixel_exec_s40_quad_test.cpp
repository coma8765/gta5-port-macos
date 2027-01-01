#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("s40 quad mismatch at line " + std::to_string(site.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned pc, std::string_view reason) {
    try { (void)lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        if (!message.contains("at byte " + std::to_string(pc)) || !message.contains(reason)) throw;
        return;
    }
    throw std::runtime_error("accepted unproven s40 quad");
}

static auto bytes(const auto& data) {
    return std::span(reinterpret_cast<const uint8_t*>(data.data()),sizeof(data));
}

int main() {
    constexpr Word wait = 0xbf8cc07f, move = 0x7e0c0280;
    // Two mandatory indirect spans share the table entry. Neither
    // requires any bytes between the base and its own displacement.
    Code code(14,move);
    code.insert(code.end(),{0xf4080b0e,0xfa0000e0,wait,       // s44:47
                            0xf4241a96,0xfa000830,wait,       // higher pair
                            0x7e00026a,0x7c0800f2,0xbea00380});
    code.resize(48,move);
    code.insert(code.end(),{0xbeb0246a,0xbf88000c,move,move,
                            0xf4080a0e,0xfa0000e0,wait,       // s40:43
                            0xf4280814,0xfa000410,wait,       // s32:35
                            0x7e000220,0x7e020221,0x7e040222,0x7e060223,
                            0xbefe0430,
                            0xf408000e,0xfa0000e0,wait,
                            0xf4201a80,0xfa000864,wait,       // higher word
                            0xf800180f,0x00000000,0xbf810000});
    constexpr auto unknown = "unproven pixel scalar read path";
    reject(code,220,unknown);
    auto active = code, skipped = code;
    active[48] = 0xbeb0247e;
    skipped[48] = 0xbeb02480;
    const auto live = lower(active), off = lower(skipped);
    check(live.reads.size() == 6 && off.reads.size() == 4);
    const auto& child = live.reads[3];
    check(live.reads[0].slot == live.reads[2].slot && live.reads[2].sgpr == 28 &&
          live.reads[2].offset == 0xe0 && live.reads[2].bytes == 16 && live.reads[2].raw);
    check(child.parent == 2 && child.offset == 0x410 && child.bytes == 16 && !child.prefix());
    check(off.reads[1].parent == 0 && off.reads[1].offset == 0x830 &&
          off.reads[3].parent == 2 && off.reads[3].offset == 0x864);
    auto bad = code;
    bad[53] += 16;
    reject(bad,208,unknown);
    bad = code;
    bad[50] = 0xbe9d0380; // replace the high pointer word
    reject(bad,208,unknown);
    bad = code;
    bad[54] |= 0x100;
    reject(bad,208,unknown);
    bad = active;
    bad[54] |= 0x100;
    reject(bad,220,"scalar dataflow");
    for (unsigned n = 0; n < 4; ++n) {
        bad = active;
        bad.insert(bad.begin()+55,0xbea80380+(n<<16)); // stale descriptor word
        ++bad[49];
        reject(bad,224,"scalar dataflow");
        bad = active;
        bad[57] |= 0x100;
        bad[58] = 0x7e000220+n;
        reject(bad,232,"scalar dataflow");
    }
    // A use beyond the restore sees the original scalar on the bypass.
    auto escape = skipped;
    escape.insert(escape.begin()+63,0x7e000220);
    check(lower(escape).source.contains("r252 = 0u;"));
    escape[48] = active[48];
    check(lower(escape).source.contains("r252 = b"+std::to_string(child.slot)+"[0];"));
    escape[48] = code[48];
    reject(escape,220,unknown);

    std::array<Word,30> users{};
    users[28] = 0x1000;
    std::array<Word,4> descriptor{0x2000,16u<<16,135,0x4dfac};
    const std::array<Word,2> pair{1,2};
    const std::array<Word,1> later{3};
    const std::array<Word,4> quad{4,5,6,7};
    Snapshot memory[]{{0x10e0,bytes(descriptor)},{0x2830,bytes(pair)},
                      {0x2864,bytes(later)},{0x2410,bytes(quad)}};
    auto mandatory = std::span(memory).first(3);
    check(archive_graphics::bind(off.reads,users,mandatory).size() == 3);
    auto missing = [&](std::span<const Snapshot> snapshots) {
        try { (void)archive_graphics::bind(live.reads,users,snapshots); }
        catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); return; }
        throw std::runtime_error("incomplete s40 binding");
    };
    missing(mandatory);
    for (unsigned n : {4u,8u,12u,15u}) {
        memory[3] = {0x2410,bytes(quad).first(n)};
        missing(memory);
    }
    memory[3] = {0x2410,bytes(quad)};
    const auto bound = archive_graphics::bind(live.reads,users,memory);
    const auto slot = std::ranges::find(bound,child.slot,&Bound::slot);
    check(bound.size() == 4 && slot != bound.end() && slot->data.size() == 16 &&
          slot->data.data() == bytes(quad).data());
    // Rebinding the parent moves both mandatory reads. The old quad
    // must no longer satisfy the child, even with the same table pointer.
    descriptor[0] = 0x4000;
    memory[1] = {0x4830,bytes(pair)};
    memory[2] = {0x4864,bytes(later)};
    check(archive_graphics::bind(off.reads,users,mandatory).size() == 3);
    missing(memory);
    memory[3] = {0x4410,bytes(quad)};
    check(archive_graphics::bind(live.reads,users,memory).size() == 4);
    memory[0] = {0x10e0,bytes(descriptor).first(15)};
    missing(memory);
}
