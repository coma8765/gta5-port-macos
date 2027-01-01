// Generated CPU controls for #2427. A raw descriptor and its children
// have separate snapshot requirements, even across a common reload.
#include "archive_vertex.hpp"
#include <source_location>

namespace {
using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;
constexpr Word drain = 0xbf8cc07f;
const Code prefix{
    0x8718ff03,255,0x9399ff03,0x80008,0x8f1a8c19,0x887c181a,0xbf900009,
    0x819a19c0,0x90fe1ac1,0xf8000941,0,0xbf8cff0f,0x819a18c0,0x90fe1ac1,
    0xf4080010,0xfa000000,drain, // s32:33 -> descriptor in s0:3
    0xf4240e80,0xfa000098,drain}; // mandatory pair [152,160)
const Code suffix{
    0xf4080010,0xfa000000,0xbefe046a,drain, // common reload before EXEC restore
    0xf4201100,0xfa000094,drain, // child [148,152)
    0xf80008cf,0x05050505,0xbf810000};

void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("descriptor control at line " + std::to_string(site.line()));
}

MetalStage translate(const Code& code) {
    return vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

void reject(const Code& code, unsigned word) {
    try { (void)translate(code); }
    catch (const std::runtime_error& e) {
        if (std::string_view(e.what()).contains("at byte " + std::to_string(word*4) + " ")) return;
        throw;
    }
    throw std::runtime_error("accepted invalid descriptor arm");
}

Code guarded(const Code& body) {
    auto code = prefix;
    code.insert(code.end(),{0x36061081,0x7d840680,0xbeea246a,0xbf880000u | Word(body.size())});
    code.insert(code.end(),body.begin(),body.end());
    code.insert(code.end(),suffix.begin(),suffix.end());
    return code;
}

Code schedule(bool reload) {
    Code body;
    // Eleven outstanding XY loads before the reload, then seven XY and one XYZW.
    for (unsigned j = 0; j < 19; ++j) {
        if (j == 11 && reload) body.insert(body.end(),{0xf4080010,0xfa000000});
        const Word view = j == 18 ? 5 : (j < 4 || (j >= 11 && j < 16) ? 2 : 3);
        body.insert(body.end(),{j == 18 ? 0xe00c2000u : 0xe0042000u,
                                0x80000005u | view << 16 | (30+2*j) << 8});
    }
    if (reload) body.insert(body.end(),{drain,0xf4300d00,0xfa000010,0xf4301100,0xfa000050});
    body.insert(body.end(),{0xbf8c4072,0x7e0a031e,0xbf8c7f71,0x7e0c0320,0xbf8c3f70});
    return body;
}

void exercise() {
    auto bypass = translate(guarded({0x7e0a0308}));
    check(bypass.source.contains("r1 = inst;") && bypass.source.contains("(0u == r0) ? r1 : id") &&
          bypass.reads.size() == 4 && bypass.reads[1].parent == 0 && bypass.reads[1].offset == 152 &&
          bypass.reads[1].bytes == 8 && bypass.reads[3].parent == 2 &&
          bypass.reads[3].offset == 148 && bypass.reads[3].bytes == 4);
    auto bad = guarded({0x7e0a0308});
    bad[bad.size()-suffix.size()+2] = 0xbefe0418;
    reject(bad,prefix.size()+3);
    const unsigned start = prefix.size()+4;
    reject(guarded(schedule(true)),start+22);
    auto vm = schedule(false);
    check(translate(guarded(vm)).reads.size() == 4);
    vm[39] = 0x7e0a0320; // vmcnt(18) retired only v30:31
    reject(guarded(vm),start+39);

    // Straight-line control: first wait drains the descriptor, second
    // drains both x16 children while leaving the last 18 VM reads pending.
    auto code = prefix;
    const auto body = schedule(true);
    code.insert(code.end(),body.begin(),body.end());
    code.insert(code.end(),{0x7e0a0234,0x7e0c0244,0xf80008cf,0x06050605,0xbf810000});
    const auto stage = translate(code);
    const auto& reads = stage.reads;
    check(reads.size() == 5 && reads[2].raw && reads[2].sgpr == 24 && !reads[2].offset &&
          reads[2].bytes == 16 && reads[3].parent == 2 && reads[4].parent == 2 &&
          reads[3].offset == 16 && reads[4].offset == 80 &&
          reads[3].bytes == 64 && reads[4].bytes == 64);
    auto pending = code;
    pending[prefix.size()+40] = 0xbf8c3f70;
    reject(pending,prefix.size()+41);
    pending = code;
    pending[prefix.size()+45] = 0xbf8c7f72;
    reject(pending,prefix.size()+body.size());

    std::array<Word,26> users{};
    users[24] = 0x1000;
    const Word descriptor[]{0x2000,16u << 16,10,0x4dfac};
    std::array<uint8_t,12> tail{};
    std::array<uint8_t,64> a{}, b{};
    Snapshot memory[]{{0x1000,{reinterpret_cast<const uint8_t*>(descriptor),16}},
                      {0x2000+148,tail},{0x2000+16,a},{0x2000+80,b}};
    (void)archive_graphics::bind(bypass.reads,users,std::span(memory).first(2));
    (void)archive_graphics::bind(reads,users,memory);
    for (unsigned n : {0u,2u,3u}) {
        auto short_read = std::to_array(memory);
        short_read[n].data = short_read[n].data.first(memory[n].data.size()-1);
        try { (void)archive_graphics::bind(reads,users,short_read); }
        catch (const Error& e) {
            check(std::string_view(e.reason) == "missing_range" &&
                  e.address == memory[n].address && e.bytes == memory[n].data.size());
            continue;
        }
        throw std::runtime_error("accepted truncated descriptor or child");
    }
}
}

int main() { exercise(); }
