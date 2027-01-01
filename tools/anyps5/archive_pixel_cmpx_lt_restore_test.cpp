#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("CMPX restore mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& code, PixelRequest request = {}) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code),request);
}

static void reject(const Code& code, unsigned pc) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const auto where = "at byte " + std::to_string(pc);
        const std::string_view message = e.what();
        if (!message.ends_with(where) && !message.contains(where+" ")) throw;
        return;
    }
    throw std::runtime_error("accepted unproven CMPX restore");
}

int main() {
    // Vary the outer mask with position.x. Distinct definitions of v0
    // reach the export from the outer bypass, inner bypass and live arm.
    const Code code{
        0xf4200a00,0xfa00000c,0xbf8cc07f,0xbe90047e,
        0x7e000280,0x7e0202f2,0x7c020480,0xbe92246a,0xbf88000a,
        0x7e0002f2,0x7e0802f2,0x7c220880,0xbf880006,
        0x100a0304,0xf4201a80,0xfa000008,0x100a0305,0xbf8cc07f,0x3e000a6a,
        0xbefe0412,0x5e000300,0x5e020301,0xbefe0410,0xf8001c0f,0x100,0xbf810000};
    const auto stage = lower(code);
    const auto& msl = stage.source;
    check(stage.reads.size() == 1 && stage.reads.front().offset == 12);
    check(msl.contains("p44 = (p24) && (rdna_compare(0u, r40, 1u))") &&
          msl.contains("p56 = (p24) && (p44) ? b0[2] : 0u") &&
          msl.contains("as_type<float>(p56) * as_type<float>(r64)") &&
          msl.contains("join76_0_44 = p44 ? r72 : r36") &&
          msl.contains("join76_0 = p24 ? join76_0_44 : r16") &&
          msl.contains("pack_rtz(join76_0)"));
    check(msl.contains("unordered ? 8u") && msl.contains("a < b ? 1u") &&
          msl.contains("(x & 0x7fffffffu) == 0u"));

    // Preserve the exact incoming bits up to the ordered comparison.
    for (Word bits : {0u,0x80000000u,1u,0x80000001u,0x7f800000u,0xff800000u,
                      0x7fc00001u,0xff800001u,0xbf800000u,0x3f800000u}) {
        auto literal = code;
        literal[10] = 0x7e0802ff;
        literal.insert(literal.begin()+11,bits);
        ++literal[8];
        const auto source = lower(literal).source;
        check(source.contains("r40 = " + std::to_string(bits) + "u;") &&
              source.contains("p48 = (p24) && (rdna_compare(0u, r40, 1u))"));
    }

    PixelRequest request;
    for (unsigned mode : {0u,16u,32u,48u}) {
        request.float_mode = mode;
        check(lower(code,request).source.contains("(r40 & 0x7fffffffu) >= 0x00800000u") ==
              !(mode & 16u));
    }
    // A cmpx with EXEC as its sole destination leaves an independent
    // VCC numeric definition intact until the local load replaces it.
    auto prior = code;
    prior[13] = 0x100a026a;
    ++prior[8];
    prior.insert(prior.begin()+11,0xbeea0381);
    check(lower(prior).source.contains("as_type<float>(1u) * as_type<float>(r20)"));

    for (auto [index,word] : std::initializer_list<std::pair<unsigned,Word>>{
        {11,0x7c220881}, // nonzero left operand
        {11,0x7c221080}, // undefined comparison VGPR
        {12,0xbf860006}, // VCCZ instead of EXECZ
        {12,0xbf880005}, // wrong join
        {13,0xbefe0a7e}, // helper expansion
        {14,0xf4200600}, // wrong scalar destination
        {16,0xbf820001}, // jump over the drain
        {17,0xbf8cc17f}, // outstanding scalar work
        {18,0x3e000a6b}, // wrong half of VCC
        {22,0xbefe0412}}) { // restore inner save twice
        auto bad = code;
        bad[index] = word;
        reject(bad,44);
    }
    auto bad = code;
    bad[19] = 0xbefe0410;
    reject(bad,32);
    bad = code;
    bad[1] = 0xfa000004; // mandatory prefix ends before the local word
    reject(bad,56);
    bad = code;
    bad[15] = 0xfa000010; // one word beyond the mandatory prefix
    reject(bad,56);
    bad = code;
    bad[16] = 0x100a026a; // premature read of VCC_LO
    reject(bad,64);
    bad = code;
    bad[2] |= 0x100; // a skipped drain cannot retire earlier work
    reject(bad,44);
}
