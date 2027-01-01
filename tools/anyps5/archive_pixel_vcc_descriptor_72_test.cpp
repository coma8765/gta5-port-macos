#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("VCC descriptor mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned pc, std::string_view why = {}) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        const auto at = "at byte " + std::to_string(pc);
        if (message.contains(why) && (message.ends_with(at) || message.contains(at+" "))) return;
        throw;
    }
    throw std::runtime_error("accepted unsafe VCC route");
}

int main() {
    constexpr Word wait = 0xbf8cc07f;
    // A waited scalar word supplies VCC_LO. Capture the vote before the
    // common pair replaces both halves. Each route consumes a different half.
    const Code code{
        0xf408080e,0xfa000020,wait,0xf4201a90,0xfa000000,
        0xbe9e047e,0xbefe0a7e,wait,0x7c1ad4f9,0x86860080,
        0x7e0c0280,0x7e0a0280,0xbf860010,
        0x7e1402f2,0xf408000e,0xfa000050,wait,
        0xf4280100,0xfa000000,wait,
        0xd5418007,0x001a0c04,0xd5418008,0x001c0b05,
        0xf4241a80,0xfa000040,wait,0x7e00026a,0xbf82000f,
        0x7e1402f2,0xf408040e,0xfa000050,wait,
        0xf4280508,0xfa000000,wait,
        0xd5418007,0x005a0c14,0xd5418008,0x005c2b05,
        0xf4241a88,0xfa000040,wait,0x7e00026b,
        0xbefe041e,0xf800180f,0x08070000,0xbf810000};
    const auto stage = lower(code);
    check(stage.reads.size() == 8 && stage.reads[2].slot == stage.reads[5].slot);
    check(stage.source.contains("join176_0 = !p32 ? r172 : r108") &&
          stage.source.contains("join176_7 = !p32 ? r144 : r80") &&
          stage.source.contains("join176_8 = !p32 ? r152 : r88"));
    for (unsigned n : {2u,5u}) {
        const auto& parent = stage.reads[n];
        const auto& quad = stage.reads[n+1];
        const auto& pair = stage.reads[n+2];
        check(parent.raw && parent.parent == -1 && parent.sgpr == 28 &&
              parent.offset == 80 && parent.bytes == 16);
        check(!quad.raw && quad.parent == int(n) && !quad.parent_word && !quad.offset && quad.bytes == 16);
        check(!pair.raw && pair.parent == int(n) && !pair.parent_word && pair.offset == 64 && pair.bytes == 8);
        const auto use = n == 2 ? "r108 = b" : "r172 = b";
        check(stage.source.contains(use + std::to_string(pair.slot) + (n == 2 ? "[0]" : "[1]")));
    }

    constexpr auto unknown = "unproven pixel scalar read path";
    for (unsigned n : {16u,19u,26u,32u,35u,42u}) {
        auto bad = code;
        bad[n] |= 0x100;
        reject(bad,56,unknown);
    }
    for (auto [index,value] : std::initializer_list<std::pair<unsigned,Word>>{
        {12,0xbf860011}, {28,0xbf82000c}, {29,0xbe9d0380},
        {30,0xf408040d}, {31,0xfa000060}, {31,0x00000050},
        {33,0xf4280500}, {33,0xf4280408}, {34,0xfa000010},
        {40,0xf4241a8a}, {41,0xfa000048}, {41,0x00000040}}) {
        auto bad = code;
        bad[index] = value;
        reject(bad,56,unknown);
    }
    auto bad = code;
    bad[25] = bad[41] = 0x00000040; // even identical dynamic offsets need a reaching value
    reject(bad,56,unknown);
    bad = code;
    bad.insert(bad.begin()+12,0xbe9d0380); // replace high pointer before the split
    reject(bad,60,unknown);
    bad = code;
    bad[7] |= 0x100;
    reject(bad,32,"scalar dataflow");
    bad = code;
    bad[29] = 0x7e140204; // s4 is not available from the other arm
    reject(bad,116,"scalar dataflow");
    for (unsigned reg : {0u,4u,16u,20u,106u,107u}) {
        bad = code;
        bad.insert(bad.begin()+44,0x7e000200+reg);
        reject(bad,176,"scalar dataflow");
    }
    // No authority for another child, even through the same parent.
    for (bool second : {false,true}) {
        bad = code;
        const unsigned insert = second ? 44 : 28;
        bad.insert(bad.begin()+insert,{second ? 0xf4240988u : 0xf4240980u,0xfa000088,wait});
        bad[second ? 28 : 12] += 3;
        reject(bad,insert*4);
    }

    PixelRequest request;
    request.users.resize(30);
    request.users[28] = 0x1000;
    std::array<Word,4> decision{0x2000,16u<<16,1,0x4dfac}, parent{0x3000,16u<<16,5,0x4dfac};
    std::array<Word,1> vote{};
    std::array<Word,4> quad{};
    std::array<Word,2> pair{};
    auto bytes = [](const auto& x) {
        return std::span(reinterpret_cast<const uint8_t*>(x.data()),sizeof(x));
    };
    Snapshot memory[]{{0x1020,bytes(decision)},{0x2000,bytes(vote)},{0x1050,bytes(parent)},
                      {0x3000,bytes(quad)},{0x3040,bytes(pair)}};
    request.memory = memory;
    auto bind_stage = [&](const auto& plan) {
        return archive_graphics::bind(plan.reads,request.users,request.memory);
    };
    auto missing = [&](const auto& plan) {
        try { bind_stage(plan); }
        catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); return; }
        throw std::runtime_error("accepted a missing descriptor or child");
    };
    check(bind_stage(stage).size() == 7);
    for (auto& range : memory) {
        const auto full = range.data;
        range.data = full.first(full.size()-1);
        missing(stage);
        range.data = full;
    }
    parent[0] += 16;
    missing(stage);
    parent[0] -= 16;
    request.users[28] += 16;
    missing(stage);
    request.users[28] -= 16;

    // A specializable SGPR predicate still selects only the requested arm.
    // Give the skipped route a missing quad and a different pair.
    for (bool first : {false,true}) {
        auto fixed = code;
        fixed[3] = 0xf4200910; // s36
        fixed[8] = 0x7c0900f9;
        fixed[9] = 0x86860024; // s36 > 0
        vote[0] = first ? 0x3f800000 : 0;
        fixed[first ? 34 : 18] += 16;
        fixed[first ? 41 : 25] -= 8;
        const auto selected = pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(fixed),request);
        check(selected.reads.size() == 5 && selected.reads[3].offset == 0 && selected.reads[4].offset == 64);
        check(bind_stage(selected).size() == 5);
        check(selected.source.contains(first ? "r108 = " : "r172 = ") &&
              !selected.source.contains(first ? "r172 = " : "r108 = "));
        vote[0] ^= 0x3f800000;
        try { bind_stage(selected); }
        catch (const Error& e) {
            check(std::string_view(e.reason) == "stale_scalar_predicate");
            continue;
        }
        throw std::runtime_error("accepted a stale VCC decision");
    }
}
