#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("SCC word mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, std::string_view why) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        if (!std::string_view(e.what()).contains(why)) throw;
        return;
    }
    throw std::runtime_error("accepted conditional scalar word");
}

// Only the unrelated quad is mandatory. In the two-word form VCC_HI
// and VCC_LO come from different buffers and retire at the same wait.
enum class Path { varying, empty, unconditional };

static Code program(bool both, Word offset, Path path) {
    constexpr Word wait = 0xbf8cc07f;
    Code code{
        both ? 0xf428080au : 0xf4280808u,0xfa000000u | offset,wait,
        0xbefc0318,0xbe98047e,0xbefe0a7e, // m0, save EXEC, WQM
        0xc8180000,0xc8190001};           // v6 = interpolated value
    const auto branch = code.size()+2;
    if (path != Path::unconditional) {
        const Word vote = path == Path::empty ? 0x85ea807e : 0x7c080cf2;
        code.insert(code.end(),{vote,0x8a986a18,0xbf840000,0xbefe0a18});
    }
    if (both) code.insert(code.end(),{0xf4201ac8,0xfa000164}); // s16 -> VCC_HI
    code.insert(code.end(),{0xf4201a86,0xfa000000,wait});      // s12 -> VCC_LO
    if (both) code.insert(code.end(),{0xd5410002,107u | (262u<<9) | (106u<<18)});
    else code.push_back(0x06040c6a); // v2 = VCC_LO + v6
    code.insert(code.end(),{0xbefe0418,0xf800180f,0x02020202,0xbf810000});
    if (path != Path::unconditional) {
        code[branch] += code.size()-branch-1;
        code.insert(code.end(),{0xbefe0480,0xf8001c00,0,0xbf810000});
    }
    return code;
}

static void exercise(bool both, Word offset) {
    reject(program(both,offset,Path::varying),"unproven pixel scalar read path at byte 48");
    const auto off = lower(program(both,offset,Path::empty));
    check(off.reads.size() == 1 && off.reads[0].sgpr == (both ? 20 : 16) &&
          off.reads[0].prefix() && off.reads[0].offset == offset && off.reads[0].bytes == 16);
    check(off.source.contains("discard_fragment") && !off.source.contains("b12["));
    auto live = program(both,offset,Path::unconditional);
    const auto stage = lower(live);
    check(stage.reads.size() == (both ? 3 : 2) && stage.reads.back().sgpr == 12 &&
          stage.reads.back().offset == 0 && stage.reads.back().bytes == 4);
    check(stage.source.contains("b12[0]"));
    if (both) {
        check(stage.reads[1].sgpr == 16 && stage.reads[1].offset == 356 &&
              stage.reads[1].bytes == 4 && stage.source.contains("b16[89]"));
    }
    live[both ? 12 : 10] |= 0x100; // lgkmcnt(1) leaves the operands unproven
    reject(live,both ? "at byte 52" : "at byte 44");

    std::array<Word,24> users{};
    auto descriptor = [&](unsigned base, Word address, Word records) {
        const Word words[]{address,16u<<16,records,0x4dfac};
        std::ranges::copy(words,users.begin()+base);
    };
    descriptor(both ? 20 : 16,0x1000,4);
    std::array<uint8_t,56> prior{};
    std::array<uint8_t,360> high{};
    std::array<uint8_t,4> low{};
    Snapshot memory[]{{0x1000,prior},{0x2000,low},{0x3000,high}};
    // Disabled bindings have neither descriptors nor snapshots.
    const auto skipped = archive_graphics::bind(off.reads,users,std::span(memory).first(1));
    check(skipped.size() == 1 && skipped.front().data.size() == offset+16);
    descriptor(12,0x2000,1);
    if (both) descriptor(16,0x3000,23);
    const auto bound = archive_graphics::bind(stage.reads,users,memory);
    check(bound.size() == stage.reads.size());
    for (unsigned index = 1; index <= (both ? 2 : 1); ++index) {
        const auto full = memory[index];
        const auto& read = index == 1 ? stage.reads.back() : stage.reads[1];
        const auto it = std::ranges::find(bound,read.slot,&Bound::slot);
        check(it != bound.end() && it->data.data() == full.data.data() && it->data.size() == full.data.size());
        memory[index].data = full.data.first(full.data.size()-1);
        try {
            archive_graphics::bind(stage.reads,users,memory);
            throw std::runtime_error("accepted truncated word");
        } catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); }
        memory[index] = full;
    }
}

int main() {
    for (Word offset : {8u,40u})
        for (bool both : {false,true}) exercise(both,offset);
}
