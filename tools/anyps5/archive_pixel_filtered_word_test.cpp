#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("filtered word at test line " + std::to_string(at.line()));
}

static PixelStage lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

// Saved coverage is filtered once, then expanded to include helpers.
// The mandatory pair from s8 covers byte zero numerically, but does not
// own the s0 descriptor. In the high-half variant the low word is also
// conditional and cannot cover the high word from s4.
static Code program(Word vote, bool high, bool filtered = true) {
    constexpr Word wait = 0xbf8cc07f;
    Code code{0xf4240a04,0xfa000010,wait}; // s40:41 from s8, prefix ends at 24
    if (filtered)
        code.insert(code.end(),{0xbe98047e,0xbefe0a7e,0x7e000280,0x7d840480,vote,
                                0x8a986a18,0xbf840000,0xbefe0a18});
    if (high) code.insert(code.end(),{0xf4201ac2,0xfa000018}); // VCC_HI
    code.insert(code.end(),{0xf4201a80,0xfa000000,wait, // VCC_LO from s0
                            high ? 0x7e00026bu : 0x7e00026au});
    if (filtered) code.push_back(0xbefe0418);
    code.insert(code.end(),{0xf800180f,0,0xbf810000});
    if (!filtered) return code;
    code[9] += code.size()-10;
    code.insert(code.end(),{0xbefe0480,0xf8001c00,0,0xbf810000});
    return code;
}

int main() {
    constexpr Word varying = 0x7d840680, keep = 0x89ea6a6a, discard = 0x85ea807e;
    for (bool high : {false,true}) {
        // Without the exit, the same loads and drain are legal and
        // each descriptor must contribute its own binding.
        const auto active = lower(program(keep,high,false));
        check(active.reads.size() == (high ? 3 : 2));
        check(active.reads[0].sgpr == 8 && active.reads[high ? 2 : 1].sgpr == 0);
        if (high) check(active.reads[1].sgpr == 4 && active.reads[1].offset == 24);

        auto pending = program(keep,high,false);
        pending[high ? 7 : 5] = 0xbf800000; // replace the final drain with a NOP
        try { lower(pending); throw std::logic_error("accepted pending VCC word"); }
        catch (const std::runtime_error& e) {
            if (!std::string_view(e.what()).contains(high ? "at byte 32" : "at byte 24")) throw;
        }

        for (Word vote : {varying,keep}) {
            try { lower(program(vote,high)); }
            catch (const std::runtime_error& e) {
                if (std::string_view(e.what()) != "unproven pixel scalar read path at byte 44") throw;
                continue;
            }
            throw std::runtime_error("accepted unverified filtered word");
        }

        const auto off = lower(program(discard,high));
        check(off.source.contains("discard_fragment") && off.reads.size() == 1);
        check(off.reads[0].sgpr == 8 && off.reads[0].prefix());
        check(off.reads[0].offset == 16 && off.reads[0].bytes == 8);
        // No backing for s0 and no bytes beyond the mandatory pair.
        const Word users[]{0,0,0,0,0,0,0,0,0x1000,16u<<16,2,0x4dfac};
        uint8_t data[24]{};
        const Snapshot memory[]{{0x1000,data}};
        const auto buffers = archive_graphics::bind(off.reads,users,memory);
        check(buffers.size() == 1 && buffers.front().data.size() == sizeof(data));
    }
}
