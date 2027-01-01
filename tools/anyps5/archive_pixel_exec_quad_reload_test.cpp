#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("quad reload mismatch at line " + std::to_string(site.line()));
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
    throw std::runtime_error("accepted unsafe quad reload at " + std::to_string(pc));
}

static auto bytes(const auto& data) {
    return std::span(reinterpret_cast<const uint8_t*>(data.data()),sizeof(data));
}

int main() {
    constexpr Word wait = 0xbf8cc07f;
    // s12:13 is untouched. Both paths require the preceding quad and a
    // lower pair via the same table entry. Only the arm needs [32,48).
    const Code varying{
        0xf4080806,0xfa000010,wait,      // s32:35 = descriptor
        0xf4280910,0xfa000010,wait,      // s36:39 = [16,32)
        0x7e000227,0x7c0800f2,           // v0 = s39, compare 1 > v0
        0xbe98246a,0xbf88000a,           // save EXEC, skip to restore
        0xf4080006,0xfa000010,wait,      // reload s0:3
        0xf4280100,0xfa000020,wait,      // s4:7 = [32,48)
        0x7e000207,0x7e020204,0x7e040205,0x7e060206,
        0xbefe0418,
        0xf4080006,0xfa000010,wait,      // fresh definition after join
        0xf4240a00,0xfa000004,wait,      // s40:41 = [4,12)
        0x7e020229,0xf800180f,0x01000100,0xbf810000};
    constexpr auto unknown = "unproven pixel scalar read path";
    reject(varying,52,unknown);
    auto bad = varying;
    bad[11] += 16; // another entry under the same pointer
    reject(bad,40,unknown);
    bad = varying;
    bad[12] |= 0x100;
    reject(bad,40,unknown);
    bad = varying;
    bad.insert(bad.begin()+8,0xbe8d0380); // replace high pointer word
    reject(bad,44,unknown);
    bad = varying;
    bad[25] = 0xfa000040; // a higher indirect pair does not own a prefix
    reject(bad,52,unknown);

    auto active = varying;
    active[8] = 0xbe98247e; // EXEC &= EXEC
    auto empty = varying;
    empty[8] = 0xbe982480; // EXEC &= 0
    const auto live = lower(active);
    const auto skip = lower(empty);
    check(live.reads.size() == 6 && skip.reads.size() == 4);
    check(live.reads[2].slot == live.reads[0].slot && live.reads[3].parent == 2 &&
          live.reads[3].offset == 32 && live.reads[3].bytes == 16 &&
          live.reads[3].slot != live.reads[1].slot && live.reads[5].parent == 4);
    check(skip.reads[3].parent == 2 && skip.reads[3].offset == 4 && skip.reads[3].bytes == 8);
    const auto child = "b" + std::to_string(live.reads[3].slot);
    for (unsigned n = 0; n < 4; ++n) {
        const auto pc = 64 + 4*((n+1)%4);
        check(live.source.contains("r" + std::to_string(pc) + " = " + child + "[" + std::to_string(n) + "]"));
        bad = active;
        bad[15] |= 0x100; // parent wait cannot drain the child
        bad[16] = 0x7e000204+n;
        reject(bad,64,"scalar dataflow");
        bad = empty;
        bad.insert(bad.begin()+21,0x7e000204+n);
        // The bypass keeps the original user word. Only fallthrough
        // carries a retired child word through this known-path join.
        check(lower(bad).source.contains("r84 = user_data[" + std::to_string(4+n) + "]"));
        bad[8] = active[8];
        check(lower(bad).source.contains("r84 = " + child + "[" + std::to_string(n) + "]"));
    }
    bad = active;
    bad[12] |= 0x100;
    reject(bad,52,"scalar dataflow");
    bad = active;
    bad.insert(bad.begin()+13,0xbe820380); // clobber one word after drain
    ++bad[9];
    reject(bad,56,"scalar dataflow");

    std::array<Word,14> users{};
    users[12] = 0x1000;
    std::array<Word,4> descriptor{0x2000,16u<<16,3,0x4dfac};
    const std::array<Word,4> before{1,2,3,4}, quad{5,6,7,8};
    const std::array<Word,2> after{9,10};
    Snapshot memory[]{{0x1010,bytes(descriptor)},{0x2010,bytes(before)},
                      {0x2004,bytes(after)},{0x2020,bytes(quad)}};
    const auto mandatory = std::span(memory).first(3);
    check(archive_graphics::bind(skip.reads,users,mandatory).size() == 3);
    const auto bound = archive_graphics::bind(live.reads,users,memory);
    check(bound.size() == 4);
    const auto slot = std::ranges::find(bound,live.reads[3].slot,&Bound::slot);
    check(slot != bound.end() && slot->data.data() == bytes(quad).data() && slot->data.size() == 16);
    auto invalid = [&](std::span<const Snapshot> data, std::string_view reason) {
        try { archive_graphics::bind(live.reads,users,data); }
        catch (const Error& e) { check(e.reason == reason); return; }
        throw std::runtime_error("accepted incomplete binding");
    };
    invalid(mandatory,"missing_range");
    for (unsigned size : {4u,8u,12u,15u}) {
        memory[3] = {0x2020,bytes(quad).first(size)};
        invalid(memory,"missing_range");
    }
    memory[3] = {0x2020,bytes(quad)};
    descriptor[2] = 2; // exactly enough for the bypass
    check(archive_graphics::bind(skip.reads,users,mandatory).size() == 3);
    invalid(memory,"buffer_bounds");
    descriptor[2] = 3;
    descriptor[0] = 0x3000;
    memory[1] = {0x3010,bytes(before)};
    memory[2] = {0x3004,bytes(after)};
    invalid(memory,"missing_range"); // old child cannot follow a new descriptor
    memory[3] = {0x3020,bytes(quad)};
    check(archive_graphics::bind(live.reads,users,memory).size() == 4);
}
