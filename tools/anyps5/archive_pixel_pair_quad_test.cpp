#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("pixel pair quad mismatch at line "+std::to_string(at.line()));
}

static PixelStage lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),9);
}

static void reject(const Code& code, unsigned pc) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view message = e.what();
        const auto where = "at byte "+std::to_string(pc);
        if (!message.ends_with(where) && !message.contains(where+" ")) throw;
        return;
    }
    throw std::runtime_error("accepted unproven quad");
}

// Generate the two coverage exits and a live SCC branch. The first quad
// is pending across both edges. Read every word only after the common wait.
static Code program(unsigned owner, unsigned extent) {
    Code code{
        0xf4200700,0xfa000010,0xf4200800u | (owner/2),0xfa000000u + extent-4,
        0xbf8cc07f,0xbefc030c,0xc8100000,0xc8110001,0xc8140100,0xc8150101,
        0x7c020880,0x8a8c6a7e,0xbf840000,0xbefe040c,
        0x7c020a80,0x8a8c6a0c,0xbf840000,0xbefe040c,
        0xf4241a80,0xfa000000,0xbf8cc07f,
        0x100008f9,0x1686266a,0x100a0af9,0x1686266b,0x7e020280,
        0xbf071c81,0xf4280004,0xfa000050,0x10000b00,0xbf85001b};
    code.insert(code.end(),5,0x10020b05);
    code.insert(code.end(),{0xbeeb03ff,0x40a00000,0xbeea03ff,0xc1200000});
    code.insert(code.end(),18,0x10020a6a);
    code.insert(code.end(),{0xf4280104,0xfa000040,0xbf8cc07f});
    for (Word n = 0; n < 8; ++n)
        code.push_back(0x7e000200u | ((n+8)<<17) | n);
    code.insert(code.end(),{0xf800180f,0x0f0c0b08,0xbf810000});
    for (unsigned edge : {12u,16u}) code[edge] |= code.size()-edge-1;
    code.insert(code.end(),{0xbefe0480,0xf8001c00,0,0xbf810000});
    return code;
}

int main() {
    const auto code = program(8,96);
    const auto stage = lower(code);
    const auto& source = stage.source;
    check(stage.reads.size()==2 && stage.reads[0].sgpr==0 && stage.reads[1].sgpr==8);
    check(source.contains("p60 = p44 && !(p56);") && source.contains("if (!p60) discard_fragment();") &&
          source.contains("bool p104 = 1u != b0[4];") && source.contains("join232_1 = !p104 ?"));
    for (unsigned n=0; n<8; ++n) {
        const auto name = std::string(n<4 ? "p108_" : "p232_")+std::to_string(n%4);
        const auto index = (n<4 ? 20 : 16)+n%4;
        check(source.contains(name+" = p60 ? b8["+std::to_string(index)+"] : 0u;") &&
              source.contains("r"+std::to_string(244+n*4)+" = "+name+";"));
    }

    // Even full coverage on the pair's s0 or on s4 cannot own s8.
    for (unsigned owner : {0u,4u}) reject(program(owner,96),108);
    for (unsigned end : {64u,80u,84u,88u,92u}) reject(program(8,end),108);
    auto bad = code;
    bad.insert(bad.begin()+5,0xbe8b0380); // replace s11 after the owner retired
    reject(bad,112);
    bad = code;
    bad[31] = 0x10020a03; // consume pending s3 on the fallthrough
    reject(bad,124);
    bad = code;
    bad[60] = 0xbf8cc17f; // lgkmcnt(1) cannot retire both quads
    reject(bad,104);
    bad = code;
    bad[29] = 0xbf068080; // SCC clobber before the branch
    reject(bad,104);

    // A draw may alias two slots; the next draw may separate them.
    std::array<Word,12> users{0x1000,16u<<16,6,0x4dfac,0,0,0,0,0x1000,16u<<16,6,0x4dfac};
    std::array<uint8_t,96> control{}, other{};
    Snapshot memory[]{{0x1000,control},{0x2000,other}};
    auto resolve = [&] { return archive_graphics::bind(stage.reads,users,memory); };
    for (unsigned n=16;n<24;++n) other[4*n]=n;
    check(resolve().back().data.data()==control.data());
    users[8]=0x2000;
    auto bound = resolve();
    check(bound.size()==2 && bound[0].data.size()==20 && bound[1].data.size()==96);
    for (unsigned n=16;n<24;++n) check(bound[1].data[4*n]==n);
    auto missing = [&](std::string_view reason) {
        try { resolve(); }
        catch (const Error& e) { check(reason==e.reason); return; }
        throw std::runtime_error("accepted incomplete independent quad binding");
    };
    users[10]=5;
    missing("buffer_bounds");
    users[10]=6;
    memory[1].data=std::span(other).first(95);
    missing("missing_range");
}
