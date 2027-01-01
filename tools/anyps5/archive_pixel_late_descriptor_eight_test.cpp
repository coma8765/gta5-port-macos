#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("late descriptor mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& words) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(words));
}

static void reject(const Code& words, std::string_view why) {
    try { lower(words); }
    catch (const std::runtime_error& e) {
        if (!std::string_view(e.what()).contains(why)) throw;
        return;
    }
    throw std::runtime_error("accepted unsafe image descriptor");
}

// A terminal SCC exit can bypass the entire image table. Moving the
// descriptor before the vote makes it mandatory even for an empty draw.
static void terminal() {
    auto program = [](Word vote, bool early, bool volume) {
        Code code{
            0xbefc031e,0xbe98047e,0xbefe0a7e,
            0x7d840480,vote,0x8a986a18,0xbf840000,0xbefe0a18,
            0xc8180000,0xc81c0100,0xc8190001,0xc81d0101,0x7e100280,
            volume ? 0xf09c0110u : 0xf0800108u,0x00480206,0xbf8c3f70,0xbefe0418,
            0xf800180f,0x02020202,0xbf810000};
        code[6] += code.size()-7 + (early ? 0 : 3);
        code.insert(code.end(),{0xbefe0480,0xf8001c00,0,0xbf810000});
        code.insert(code.begin()+(early ? 0 : 8),{0xf40c080e,0xfa000040,0xbf8cc07f});
        return code;
    };
    constexpr Word empty = 0x85ea807e, all = 0x89ea6a6a, varying = 0x7d840680;
    reject(program(varying,false,true),"unproven pixel scalar read path at byte 32");
    const auto off = lower(program(empty,false,true));
    check(off.reads.empty() && off.samples.empty() && off.source.contains("discard_fragment"));
    const auto prior = lower(program(empty,true,true));
    check(prior.reads.size() == 1 && prior.samples.empty());
    // Even an unconditional table read does not prove support for a
    // volume sample inside the terminal filter. Use 2D as the control.
    reject(program(all,true,true),"unsupported pixel operation at byte 64");
    const auto live = lower(program(all,true,false));
    check(live.reads.size() == 1 && live.reads[0].offset == 64 && live.reads[0].bytes == 32);
    check(live.samples.size() == 1 && live.samples.front() == Sample{{0,0},{-1,8},false});
    check(live.source.find("image0.sample") < live.source.find("discard_fragment"));
}

// The neighboring entry at [64,96) cannot supply [32,64). Keep a VM
// result in flight across the descriptor drain. Explicit level zero
// isolates resource and queue checks from implicit derivative rules.
static void restored() {
    const Code varying{
        0xbefc031e,                     // m0 = s30
        0xf40c0b0e,0xfa000040,0xbf8cc07f, // s44:51
        0xc8020002,0x7e020280,0x7e040280,0x7e060280,0x7c0800f2,
        0xbe98246a,0xbf880008,
        0xf09c0108,0x00400300,           // v3, direct image
        0xf40c0c0e,0xfa000020,0xbf8cc07f, // s48:55
        0xf09c0108,0x004c0200,0xbf8c3f70, // v2, table image
        0xbefe0418,0xf800180f,0x03020302,0xbf810000};
    reject(varying,"unproven pixel scalar read path at byte 52");
    auto active = varying;
    active[9] = 0xbe98247e;
    auto empty = varying;
    empty[9] = 0xbe982480;
    const auto off = lower(empty);
    const auto on = lower(active);
    check(off.reads.size() == 1 && off.samples.empty() && !off.source.contains(".sample("));
    check(on.reads.size() == 2 && on.samples.size() == 2 &&
          on.samples[0] == Sample{{-1,0},{-1,8}} && on.samples[1] == Sample{{1,0},{-1,8}});
    auto bad = active;
    bad[15] |= 0x100; // LGKM still pending
    reject(bad,"at byte 64");
    bad = active;
    bad[18] |= 1; // VM still pending
    reject(bad,"at byte 80");

    std::array<Word,30> users{};
    users[28] = 0x1000;
    std::array<uint8_t,32> earlier{}, image{};
    Snapshot memory[]{{0x1040,earlier},{0x1020,image}};
    check(archive_graphics::bind(off.reads,users,std::span(memory).first(1)).size() == 1);
    const auto bound = archive_graphics::bind(on.reads,users,memory);
    check(bound.size() == 2);
    const auto it = std::ranges::find(bound,on.reads[1].slot,&Bound::slot);
    check(it != bound.end() && it->data.data() == image.data() && it->data.size() == image.size());
    for (auto part : {std::span(image).first(28),std::span(image).last(28)}) {
        memory[1] = {0x1020u + unsigned(part.data()-image.data()),part};
        try {
            archive_graphics::bind(on.reads,users,memory);
            throw std::runtime_error("accepted partial image");
        } catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); }
    }
}

int main() {
    terminal();
    restored();
}
