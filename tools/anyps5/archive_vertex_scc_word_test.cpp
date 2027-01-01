#include "archive_vertex.hpp"
#include <iostream>

namespace {
using Code = std::vector<uint32_t>;
using namespace archive_graphics;

Code fixture() {
    // Generate NGG connectivity and vertex masks with scratch s20:22.
    return {
        0x8714ff03,255,0x9395ff03,0x80008,0x8f168c15,0x887c1416,0xbf900009,
        0x819615c0,0x90fe16c1,0xf8000941,0,0xbf8cff0f,0x819614c0,0x90fe16c1,
        0xf4200604,0xfa000008, // b0[2] -> s24, covers bytes [0,12)
        0xbf8cc07f,0xbf088018, // compare retired s24 > 0
        0x7e0c0305,           // v6 = id
        0xbf840008,           // outer skip to export
        0x7e0c0308,           // v6 = inst
        0xf4201a84,0xfa000004,// private word b0[1]
        0x7e0e0305,0xbf8cc07f,
        0xbf076a80,0xbf840001,// 0 != word, skip one move
        0x7e0c0305,
        0xf80008cf,0x06060606,0xbf810000
    };
}

MetalStage translate(const Code& code) {
    return vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

void reject(const Code& code, unsigned pc) {
    try {
        (void)translate(code);
    } catch (const std::runtime_error& e) {
        if (std::string(e.what()).contains("at byte " + std::to_string(pc) + " ")) return;
        throw;
    }
    throw std::runtime_error("expected rejection at byte " + std::to_string(pc));
}

void reject(unsigned at, uint32_t replacement) {
    auto code = fixture();
    code.at(at) = replacement;
    reject(code,at == 27 ? 108 : 84);
}
}

int main() {
    for (auto test : {0xbf076a80u,0xbf08806au}) {
        auto code = fixture();
        code[25] = test;
        for (unsigned offset : {0u,4u,8u}) {
            code[22] = 0xfa000000u | offset;
            auto stage = translate(code);
            const auto select = test == 0xbf076a80u ? "(0u != r3)" : "(r3 > 0u)";
            if (!stage.source.contains(std::string(select) + " ? r4 : r1") ||
                !stage.source.contains("(b0[2] > 0u) ? r5 : r0"))
                throw std::runtime_error("incorrect inner or outer join");
            if (stage.reads.size() != 1 || stage.reads[0].offset != 8 || stage.reads[0].bytes != 4 ||
                !stage.source.contains("(b0[2] > 0u) ? b0[" + std::to_string(offset/4) + "] : 0u"))
                throw std::runtime_error("incorrect guarded prefix or skip");
        }
    }
    reject(21,0xf4201a86); // unbound descriptor
    reject(22,0xfa00000c); // first byte beyond prefix
    reject(22,0xfa000002); // unaligned
    reject(18,0x80188018); // intervening SCC writer
    reject(19,0xbf850008); // reversed branch
    reject(19,0xbf840004); // join before drain
    reject(23,0x7e0e026a); // pending word
    reject(24,0xbf8c3f70); // VM wait only
    reject(25,0xbf076b80); // wrong half
    reject(26,0xbf840002); // inside export
    reject(27,0x7e0c026a); // consumed private word
    auto code = fixture();
    code.insert(code.begin()+28,0x7e0c026a);
    reject(code,112); // join must discard private state
    code[28] = 0x7e0c026b;
    reject(code,112);
    code[28] = 0xbf840001;
    code.insert(code.begin()+29,0x7e0c0305);
    reject(code,112);

    code = fixture();
    code.insert(code.begin()+17,0xbe880380); // replace descriptor low word
    reject(code,88);
    code = fixture();
    code.insert(code.begin()+17,{0xf4200644,0xfa000004});
    reject(code,92);
    code = fixture();
    code.insert(code.begin()+18,0xbf840001);
    reject(code,88);
    code = fixture();
    code.insert(code.begin()+19,160,0x7e0c0305);
    (void)translate(code); // long SCC-preserving schedule
    std::cout << "SCC word controls passed\n";
}
