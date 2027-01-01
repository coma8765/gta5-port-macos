#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("taken SCC quad at line " + std::to_string(at.line()));
}

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

int main() {
    constexpr Word wait = 0xbf8cc07f;
    // s0:3 binds [0,28). Compare its last word before overwriting VCC.
    // The taken arm consumes s8:11, then only v3 may escape the join.
    const Code code{
        0xf4201a80,0xfa000018,0xbe90047e,0xbefe0a7e,wait,
        0xbf076a80,0x7e0002f2,0x7e020280,0xbf840003,
        0xbeea0380,0x7e060281,0xbf820008,
        0xf4280200,0xfa000008,wait,
        0xd5410002,0x100u | (8u<<9) | (11u<<18),
        0x3e040009,
        0xd5410003,10u | (0x101u<<9) | (0x102u<<18),
        0xbefe0410,0xf800180f,0x03030303,0xbf810000};
    const auto stage = lower(code);
    const auto& s = stage.source;
    check(stage.reads.size() == 1 && stage.reads.controls.empty());
    check(stage.reads[0].prefix() && stage.reads[0].sgpr == 0 &&
          stage.reads[0].offset == 24 && stage.reads[0].bytes == 4);
    check(s.contains("p20 = 0u != b0[6]"));
    for (unsigned n = 0; n < 4; ++n)
        check(s.contains("p48_" + std::to_string(n) + " = !p20 ? b0[" +
                         std::to_string(n+2) + "] : 0u;"));
    check(s.contains("as_type<float>(p48_0) + as_type<float>(p48_3)") &&
          s.contains("as_type<float>(p48_1) * as_type<float>(r24) + as_type<float>(r60)") &&
          s.contains("as_type<float>(p48_2) * as_type<float>(r28) + as_type<float>(r68)"));
    check(s.contains("join80_3 = !p20 ? r72 : r40;") &&
          s.contains("uint4(join80_3, join80_3, join80_3, join80_3)"));

    // Fallthrough can replace the same scalar pair with a comparison mask.
    auto masks = code;
    masks.insert(masks.begin()+10,{0x7c0200f9,0x0686886a});
    masks[8] += 2;
    check(lower(masks).source.contains("join88_3 = !p20 ? r80 : r48;"));

    // A real join at the target uses the normal unconditional read path.
    auto common = code;
    common[11] = 0x7e060282;
    const auto both = lower(common);
    check(both.reads.size() == 2 && both.reads[1].bytes == 16 &&
          both.reads[1].offset == 8 && !both.source.contains("p48_0"));

    auto reject = [](const Code& bad, unsigned pc, std::string_view reason = {}) {
        try { lower(bad); }
        catch (const std::runtime_error& e) {
            const std::string_view message(e.what());
            if (!message.contains("at byte " + std::to_string(pc)) || !message.contains(reason)) throw;
            return;
        }
        throw std::runtime_error("accepted unsafe SCC quad at " + std::to_string(pc));
    };
    constexpr auto unknown = "unproven pixel scalar read path";
    for (auto [index,value] : std::initializer_list<std::pair<unsigned,Word>>{
             {1,0xfa000010},      // prefix one word short
             {12,0xf4280202},     // unrelated descriptor
             {13,0xfa000010},     // quad extends past the required prefix
             {14,wait | 0x100},   // lgkmcnt(1)
             {17,0x3e04000a},     // wrong middle word
             {8,0xbf850003}}) {   // SCC1 reverses the arms
        auto bad = code;
        bad[index] = value;
        reject(bad,48,unknown);
    }
    auto bad = code;
    bad.insert(bad.begin()+8,0xbf060480); // replace SCC with a user comparison
    reject(bad,52,unknown);
    bad = code;
    bad.insert(bad.begin()+8,0xbe810380); // replace one descriptor word
    reject(bad,52,unknown);
    bad = code;
    bad.insert(bad.begin()+8,{0xf4200500,0xfa000000}); // unrelated outstanding read
    reject(bad,56,unknown);
    bad = code;
    bad[4] |= 0x100;
    reject(bad,20,"scalar dataflow");
    for (Word n = 0; n < 4; ++n) {
        bad = code;
        bad.insert(bad.begin()+20,0x7e080208+n);
        reject(bad,80); // join cannot expose conditional SGPRs
    }

    // The same binding plan handles both outcomes and requires the full
    // prefix even if the current draw skips the quad.
    std::array<Word,4> users{0x1000,16u<<16,2,0x4dfac};
    std::array<uint8_t,28> first{}, moved{};
    moved[27] = 0x80;
    Snapshot memory[]{{0x1000,first},{0x2000,moved}};
    for (unsigned n : {0u,1u}) {
        users[0] = 0x1000*(n+1);
        const auto bound = archive_graphics::bind(stage.reads,users,memory);
        check(bound.size() == 1 && bound[0].data.size() == 28 &&
              bound[0].data.data() == memory[n].data.data());
        Word control;
        std::memcpy(&control,bound[0].data.data()+24,4);
        check((control == 0) == (n == 0));
    }
    memory[1].data = std::span(moved).first(27);
    try { archive_graphics::bind(stage.reads,users,memory); }
    catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); return 0; }
    throw std::runtime_error("accepted truncated direct prefix");
}
