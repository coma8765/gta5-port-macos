#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>
using namespace archive_graphics;
using Code = std::vector<uint32_t>;
static PixelStage translate(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),9);
}

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("pixel pair comparison at line "+std::to_string(at.line()));
}

int main() {
    // Both scalar buffers are mandatory here. The second prefix ends
    // exactly at +96, covering both live-only quads without a new demand.
    Code code{
        0xf4200700,0xfa000010,0xf4200804,0xfa00005c,0xbf8cc07f,0xbefc030c,
        0xc8100000,0xc8110001,0xc8140100,0xc8150101,
        0x7c020880,0x8a8c6a7e,0xbf840000,0xbefe040c,
        0x7c020a80,0x8a8c6a0c,0xbf840000,0xbefe040c,
        0xf4241a80,0xfa000000,0xbf8cc07f,
        0x100008f9,0x1686266a,0x100a0af9,0x1686266b,0x7e020280};
    const auto cmp = code.size();
    code.insert(code.end(),{0xbf071c81,0xf4280004,0xfa000050,0x10000b00,0xbf85001b});
    code.resize(cmp+10,0x10020b05);
    code.insert(code.end(),{0xbeeb03ff,0x40a00000,0xbeea03ff,0xc1200000});
    code.resize(cmp+32,0x10020a6a);
    code.insert(code.end(),{0xf4280104,0xfa000040,0xbf8cc07f,0x7e040204,
                            0xf800180f,0x02020100,0xbf810000});
    for (auto n : {12,16}) code[n] |= code.size()-n-1;
    code.insert(code.end(),{0xbefe0480,0xf8001c00,0,0xbf810000});
    const auto stage = translate(code);
    const auto& source = stage.source;
    check(stage.reads.size()==2 && stage.reads[0].sgpr==0 && stage.reads[0].offset==16 &&
          stage.reads[1].sgpr==8 && stage.reads[1].offset==92 && stage.reads[1].bytes==4);
    check(source.contains("p60 = p44 && !(p56);") && source.contains("if (!p60) discard_fragment();"));
    check(source.contains("bool p104 = 1u != b0[4];") && source.contains("uint r100 = 0u;"));
    check(source.contains("join232_1 = !p104 ? r228 : r100;"));
    check(source.contains("p108_3 = p60 ? b8[23] : 0u;") &&
          source.contains("p232_0 = p60 ? b8[16] : 0u;") && source.contains("r244 = p232_0;"));

    // Compare the emitted expressions with the two wave exits and
    // SCC1 bypass. A helper outside exact EXEC cannot make a wave live.
    for (unsigned exec=0; exec<16; ++exec)
        for (unsigned x=0; x<16; ++x)
            for (unsigned y=0; y<16; ++y)
                for (unsigned word : {0u,1u,2u,0xffffffffu}) {
                    const unsigned first = exec & ~x;
                    const unsigned second = first & ~y;
                    unsigned writes = 0, live = 0;
                    for (unsigned lane : {1u,2u,4u,8u}) {
                        if (!(exec & lane)) continue;
                        const bool keep = !(x & lane) && !(y & lane);
                        const bool scc = 1u != word;
                        if (keep) live |= lane;
                        if (keep && !scc) writes |= lane;
                    }
                    check(live==second && writes==(word==1 ? second : 0u));
                }

    // The scalar comparison must read the current binding on each draw.
    // No newly required bytes may hide behind a larger snapshot.
    using namespace ps5::gpu;
    std::array<Word,12> users{0x1000,16u<<16,2,0x4dfac,0,0,0,0,0x3000,16u<<16,6,0x4dfac};
    std::array<uint8_t,20> one{}, two{};
    one[16]=1;
    two[16]=2;
    std::array<uint8_t,96> quad{};
    Snapshot memory[]{{0x1000,one},{0x2000,two},{0x3000,quad}};
    for (Word address : {0x1000u,0x2000u}) {
        users[0]=address;
        const auto bound = archive_graphics::bind(stage.reads,users,memory);
        check(bound.size()==2 && bound[0].slot==0 && bound[1].slot==8 &&
              bound[0].data.size()==20 && bound[1].data.size()==96 &&
              bound[0].data[16]==address/0x1000);
    }
    memory[2].data=std::span(quad).first(95);
    try { (void)archive_graphics::bind(stage.reads,users,memory); check(false); }
    catch (const Error& e) { check(std::string_view(e.reason)=="missing_range"); }

    auto bad = [&](unsigned index, uint32_t value) {
        auto changed = code;
        changed[index] = value;
        try { (void)translate(changed); }
        catch (const std::runtime_error& e) {
            if (!std::string_view(e.what()).contains("at byte")) throw;
            return;
        }
        throw std::runtime_error("accepted mutation "+std::to_string(index));
    };
    bad(1,0xfa000014);             // wrong control word
    bad(2,0xf4200704);             // replace s28 before the filters
    bad(2,0xf4200802);             // no mandatory s8 prefix
    bad(3,0xfa000058);             // misses the last DWORD
    bad(4,0xbf8cc17f);             // unretired control
    bad(13,0xbefe040e);            // different EXEC
    bad(15,0x8a8c6a7e);            // drop first filter
    bad(20,0xbf8cc17f);            // early pair use
    bad(cmp,0xbf076a81);           // conditional VCC is not the control
    bad(cmp+1,0xf4280704);         // quad aliases s28
    bad(cmp+3,0xbf068080);         // clobber SCC
    bad(cmp+4,0xbf84001b);         // opposite polarity
    bad(cmp+4,0xbf85001a);         // wrong join
    bad(cmp+5,0x10020a00);         // pending s0
    bad(cmp+12,0xbe9c03ff);        // scratch literal replaces s28
    bad(cmp+34,0xbf8cc17f);        // incomplete common drain
    bad(cmp+35,0x7e04026a);        // skipped literal must not escape
}
