#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("nested parent mismatch at line " + std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void reject(const Code& code, unsigned index, std::string_view why = {}) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        const auto site = "at byte " + std::to_string(index*4);
        if (message.contains(why) && (message.ends_with(site) || message.contains(site+" "))) return;
        throw;
    }
    throw std::runtime_error("accepted an unowned nested read");
}

int main() {
    constexpr Word wait = 0xbf8cc07f, vm = 0xbf8c3f70;
    Code code{0xf4200906,0xfa000000,wait,0xbe9e047e,0xbefe0a7e,
              0x7c0900f9,0x86860024,0x7e0c0280,0x7e0a0280,0xbf860000};
    auto route = [&](unsigned base) {
        const Word parent = 0xf408000e|(base<<6), pair = base+4;
        code.insert(code.end(),{
            0x7e1402f2,parent,0xfa000060,wait,
            0xf4280100|(base<<6)|(base>>1),0xfa000000,wait,
            0xd5418007,0x001a0c04+base+(base<<18),
            0xd5418008,0x001c0b05+(base<<9)+(base<<18),
            0xf4241a80|(base>>1),0xfa000040,wait,
            0x7e184907,0x7e1c4908,0xd5410009,107u|(270u<<9)|(268u<<18),
            0x7e160f09,0xe0002000,0x80060b0b,vm,0x7c1d00f9,0x8606000b,
            0xbe80246au|(pair<<16),0xbf880004});
        const unsigned nested = code.size();
        code.insert(code.end(),{parent,0xfa000050,wait,0x7e140200u|base,
                               0xbefe0400u|pair,0x7e0e470b,0x7e160307});
        return nested;
    };
    const unsigned a = route(0);
    const unsigned jump = code.size();
    code.push_back(0xbf820000);
    code[9] += code.size()-10;
    const unsigned b = route(16);
    const unsigned join = code.size();
    code[jump] += join-jump-1;
    // An unrelated move separates the VCC join and the mandatory quad.
    code.insert(code.end(),{0x7e1e0280,0xf408080e,0xfa000050,wait,
                            0xf4200a10,0xfa0008e4,wait,0x7e000228,
                            0xbefe041e,0xf800180f,0x000b0a00,0xbf810000});
    const auto stage = lower(code);
    check(stage.reads.size() == 11 && stage.buffers.size() == 1 &&
          stage.buffers[0].descriptor == DescriptorRef{-1,24});
    for (unsigned n : {4u,8u,9u}) {
        const auto& r = stage.reads[n];
        check(r.raw && r.parent == -1 && !r.soffset && !r.program && r.sgpr == 28 &&
              r.offset == 80 && r.bytes == 16 && r.slot == stage.reads[9].slot);
    }
    check(stage.reads[10].parent == 9 && stage.reads[10].offset == 2276 && stage.reads[10].bytes == 4);
    check(stage.source.contains("join160_10_136 = p128 ? r156 : r40;") &&
          stage.source.contains("join296_10_272 = p264 ? r292 : r176;") &&
          stage.source.contains("join308_10 = !p20 ? join296_10_272 : join160_10_136;") &&
          stage.source.contains("rint(as_type<float>(word116_0))") &&
          stage.source.contains("rint(as_type<float>(word252_0))") &&
          stage.source.contains("join308_11 = !p20 ? r304 : r168;"));

    constexpr auto unknown = "unproven pixel scalar read path";
    for (auto [index,value] : std::initializer_list<std::pair<unsigned,Word>>{
            {join+1,0xf408080d}, {join+2,0xfa000060}, {join+2,0x00000050},
            {join+3,wait+0x100}, {join,0xbe9d0380}, {join,0xbf820003},
            {a+1,0xfa000060}, {b+1,0xfa000060}, {b,0xf408040d},
            {a+2,wait+0x100}, {b+2,vm}}) {
        auto bad = code;
        bad[index] = value;
        reject(bad,a,unknown);
    }
    auto bad = code;
    bad.erase(bad.begin()+join+1,bad.begin()+join+8);
    reject(bad,a,unknown);
    // An SCC bypass can skip the only matching read. Moving that read
    // after reconvergence makes it mandatory.
    bad = code;
    bad.insert(bad.begin()+join,{0xbf088024,0xbf840004});
    reject(bad,a,unknown);
    bad[join+1] = 0xbf840001;
    check(lower(bad).reads.size() == 11);

    // The earlier lookalike in the skipped interval must not discharge
    // the obligation, even when the offset and pointer are identical.
    bad = code;
    bad.insert(bad.begin()+join,{0xbf088024,0xbf840003,0xf408020e,0xfa000050,wait});
    const auto decoded = ShaderRecompiler::RdnaInstructionDecoder{}.Decode(bad);
    const auto* reload = ShaderRecompiler::FindInstructionAtProgramCounter(decoded,a*4);
    check(reload && PixelVccParent212::common(decoded,*reload,join*4) == (join+6)*4);

    for (unsigned n : {a,b}) {
        bad = code;
        bad[n-8] = 0x7e160f07; // v7 is live but bypasses the immediately preceding MAD
        reject(bad,a-7);
        bad = code;
        bad[n-5] = vm+1;
        reject(bad,a-7);
        bad = code;
        bad[n+4] ^= 16; // wrong restore pair
        reject(bad,a-2);
        bad = code;
        bad[n+5] = n == a ? 0x7e0e0200 : 0x7e0e0210;
        reject(bad,n+5,"scalar dataflow"); // local descriptor escaped the mask
    }
    // The same optional child on both routes still has two EXECZ bypasses.
    auto child = [&](Code& out, unsigned n) {
        out[n == a ? 9 : jump] += 3;
        out[n-1] += 3;
        out.insert(out.begin()+n+3,{n == a ? 0xf4241a80u : 0xf4241a88u,0xfa000de0,wait});
    };
    bad = code;
    child(bad,b);
    reject(bad,b+3,unknown);
    child(bad,a);
    reject(bad,a+3,unknown);

    std::array<Word,30> users{};
    users[12] = 0x1000;
    users[13] = 16u<<16;
    users[14] = 1;
    users[15] = 0x4dfac;
    users[28] = 0x2000;
    std::array<Word,4> outer{0x3000,16u<<16,5,0x4dfac}, parent{0x4000,16u<<16,223,0x4dfac};
    std::array<uint8_t,16> quad{};
    std::array<uint8_t,8> pair{}, optional{};
    std::array<uint8_t,4> vote{}, word{};
    auto bytes = [](const auto& data) {
        return std::span(reinterpret_cast<const uint8_t*>(data.data()),sizeof(data));
    };
    Snapshot memory[]{{0x1000,vote},{0x2060,bytes(outer)},{0x3000,quad},{0x3040,pair},
                      {0x2050,bytes(parent)},{0x48e4,word},{0x4de0,optional}};
    const auto mandatory = std::span(memory).first(6);
    check(archive_graphics::bind(stage.reads,users,mandatory).size() == 8);
    auto missing = [&](const auto& reads, auto snapshots) {
        try { archive_graphics::bind(reads,users,snapshots); }
        catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); return; }
        throw std::runtime_error("accepted incomplete binding");
    };
    memory[4].data = bytes(parent).first(15);
    missing(stage.reads,mandatory);
    memory[4].data = bytes(parent);
    // Independently request the pair through each retired parent.
    // Descriptor bounds and the existing word alone cannot supply it.
    for (int n : {4,8}) {
        std::vector<Read> reads(stage.reads.begin(),stage.reads.end());
        reads.push_back(Read{28,3552,8,false,n,0,29});
        missing(reads,mandatory);
        memory[6].data = std::span(optional).first(7);
        missing(reads,std::span(memory));
        memory[6].data = optional;
        check(archive_graphics::bind(reads,users,memory).size() == 9);
    }
}
