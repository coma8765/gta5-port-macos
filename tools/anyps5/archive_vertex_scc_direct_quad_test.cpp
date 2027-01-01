// Generated CPU-only primitive. Use archive_vertex_test's frontend flags.
#include "archive_vertex.hpp"
#include <source_location>

namespace {
using namespace archive_graphics;
using Code = std::vector<unsigned>;
constexpr unsigned drain = 0xbf8cc07f;
void check(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok) throw std::runtime_error("direct quad control at line " + std::to_string(where.line()));
}

MetalStage lower(const Code& body) {
    Code code{0x871cff03,255,0x939dff03,0x80008,0x8f1e8c1d,0x887c1c1e,0xbf900009,
              0x819e1dc0,0x90fe1ec1,0xf8000941,0,0xbf8cff0f,0x819e1cc0,0x90fe1ec1};
    code.insert(code.end(),body.begin(),body.end());
    code.insert(code.end(),{0xf80008cf,0x08050805,0xbf810000});
    return vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

// s40 supplies the predicate and is later replaced by the private quad.
// A single mandatory word covers [0,96). Read both ends of each interval.
const Code valid{
    0xf4200a08,0xfa000004,0xf4200f0c,0xfa00005c,drain,
    0xbf088028,0x7e0c0305,0xbf840009,
    0xf4280a0c,0xfa000050,0xf430000c,0xfa000010,drain,
    0x7e0a0228,0x7e10022b,0x060a0a00,0x0610100f};

void reject(Code code, std::source_location site = std::source_location::current()) {
    try { lower(code); }
    catch (const std::runtime_error&) { return; }
    check(false,site);
}
}

int main() {
    const auto stage = lower(valid);
    check(stage.reads.size() == 2 && stage.reads.back().offset == 92);
    const auto& text = stage.source;
    for (unsigned j = 4; j < 24; ++j)
        check(text.contains("(b8[1] > 0u) ? b16[" + std::to_string(j) + "] : 0u"));
    check(text.contains("(b8[1] > 0u) ? r23 : id;") &&
          text.contains("(b8[1] > 0u) ? r24 : inst;"));
    check(text.contains("r21 = r1;") && text.contains("r22 = r4;") &&
          text.contains("as_type<float>(r5)") && text.contains("as_type<float>(r20)"));

    // An indirect predicate word is also valid. A VCC move preserves SCC.
    auto indirect = valid;
    indirect.insert(indirect.begin(),{0xf4080c08,0xfa000000,drain});
    indirect[3] = 0xf4200a18;
    indirect[9] = 0xbeea0380;
    const auto child = lower(indirect);
    check(child.reads.size() == 3 && child.reads[1].parent == 0 &&
          child.source.contains(" ? b16[23] : 0u"));

    auto change = [](unsigned index, unsigned word) {
        auto code = valid;
        code[index] = word;
        return code;
    };
    reject(change(3,0xfa000058)); // four bytes short
    reject(change(2,0xf4200f0a)); // wrong descriptor
    reject(change(6,0xbf068080)); // SCC redefined
    reject(change(6,0xbe980380)); // s24 replaced
    reject(change(7,0xbf850009)); // SCC1
    reject(change(7,0xbf860009)); // VCCZ
    reject(change(7,0xbf840004)); // target before retirement
    reject(change(9,0xfa000051)); // unaligned
    reject(change(10,0xf430000a)); // second descriptor
    reject(change(11,0xfa000024)); // wide read ends at byte 100
    reject(change(8,0xf428020c)); // overlaps wide destination
    auto early = valid;
    early.insert(early.begin()+10,0x7e0a0228); // read between issues
    ++early[7];
    reject(early);
    reject(change(12,0xbf8c3f70)); // VM wait only
    reject(change(12,0x7e0a0228)); // early quad use
    reject(change(12,0x7e0a020f)); // early wide use
    for (unsigned src : {40,43,0,15}) {
        auto code = valid;
        code.push_back(0x7e0a0200 | src);
        reject(code); // private definitions cannot escape
    }
}
