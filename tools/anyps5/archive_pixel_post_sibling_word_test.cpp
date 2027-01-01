#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("post-sibling word mismatch at line " + std::to_string(site.line()));
}

static void reject(const Code& code, unsigned pc) {
    try { lower(code); }
    catch (const std::runtime_error& e) {
        const auto where = "at byte " + std::to_string(pc);
        const std::string_view message = e.what();
        if (!message.ends_with(where) && !message.contains(where+" ")) throw;
        return;
    }
    throw std::runtime_error("accepted unsafe word at " + std::to_string(pc));
}

struct Example {
    // A direct pair at +28 owns [0,36). Keep the guarded pair at +0
    // and the post-restore word at +24 within that one upload.
    Code code{0xf4240a06,0xfa00001c,0xbf8cc07f,0x7e080280,0x7e0a0280,
              0x7d840480,0xbe96246a,0xbf880000,
              0xf4240606,0xfa000000,0xbf8cc07f,
              0x7e140302,0x7e200303,0x7e100218,0x7e120219};
    unsigned word;

    explicit Example(unsigned stages = 2) {
        std::vector<size_t> edges;
        for (unsigned n = 0; n <= stages; ++n) {
            code.insert(code.end(),{0x7c0210f9,n ? 0x06269a13u : 0x06269a0au,
                                    0x7c0212f9,n ? 0x06269c14u : 0x06269c10u,
                                    0x88ea1c1a,n ? 0xbeea246au : 0xbe98246au,0xbf880000});
            edges.push_back(code.size()-1);
            for (unsigned k = 0; k < 2; ++k) {
                if (!n) code.push_back(k ? 0x7e280310 : 0x7e26030a);
                code.insert(code.end(),{0xbeea241au+2*k,0xbf880006,
                                        0x1e001410,0x20020011,0x1e002010,0x20000011,
                                        0xf09c0808,0x00401300u+(k<<8),0xbefe046a});
            }
            code.push_back(0xbf8c3f70);
            code.insert(code.end(),{0x7e080313,0x7e0a0314});
        }
        for (auto edge : edges) code[edge] += code.size()-edge-1;
        code.push_back(0xbefe0418);
        word = code.size();
        // Both halves of the descriptor become masks before lgkmcnt(0).
        // s24 is consumed once before the full pair is defined again.
        code.insert(code.end(),{0xf4200606,0xfa000018,0x7c0c08f9,0x06068c05,
                                0x7c0208f9,0x06268e05,0xbf8cc07f,0x10080818,0x87980e0c});
        code[7] += code.size()-8;
        code.insert(code.end(),{0xbefe0416,0xf800180f,0x05040504,0xbf810000});
    }
};

int main() {
    const Example e;
    const auto w = e.word;
    const auto stage = lower(e.code);
    check(stage.reads.size() == 1 && stage.reads[0].prefix() && stage.reads[0].sgpr == 12 &&
          stage.reads[0].offset == 28 && stage.reads[0].bytes == 8);
    // All sibling paths, including an empty union, rejoin under p20.
    // The old EXEC pair and the later mask must not replace the word.
    for (auto text : {"join404_4_312 = p308 ? r396 : r284;",
                      "join404_4_200 = p196 ? join404_4_312 : r172;",
                      "join404_4_80 = p76 ? join404_4_200 : r12;",
                      "p408 = p20 ? b12[6] : 0u;",
                      "r436 = as_type<uint>(as_type<float>(p408) * as_type<float>(join404_4_80));",
                      "p440 = p416 && p424;", "join444_4 = p20 ? r436 : r12;"})
        check(stage.source.contains(text));
    const Example deep(9);
    check(lower(deep.code).source.contains("p" + std::to_string(deep.word*4) + " = p20 ? b12[6] : 0u;"));

    auto c = e.code;
    c[w+1] = 0xfa000020; // last whole word in the prefix
    check(lower(c).source.contains("p408 = p20 ? b12[8] : 0u;"));
    c[w+1] += 4;
    reject(c,w*4);
    c[6] = 0xbe962480; // empty outer EXEC skips even the out-of-range word
    const auto skipped = lower(c);
    check(skipped.reads.size() == 1 && !skipped.source.contains("p408") &&
          !skipped.source.contains("texel"));
    c = e.code;
    c[1] = 0xfa000014; // exact end at 28
    check(lower(c).reads.size() == 1);
    c[1] -= 4; // only the earlier pair is covered
    reject(c,w*4);
    for (unsigned n = 0; n < 4; ++n) {
        c = e.code;
        c[w-2] = 0xbe8c0380u + (n<<16); // conditional clobber before restore
        reject(c,w*4);
    }
    for (auto [offset,value] : std::initializer_list<std::pair<unsigned,Word>>{
        {0,0xf4200604}, // different descriptor
        {0,0xf4200646}, // high half of the saved pair
        {1,0xfa000019}, // unaligned word
        {1,0x20000018}, // dynamic displacement
        {3,0x06069805}, // mask overwrites pending destination
        {6,0xbf8cc17f}, // stale lgkmcnt
        {6,0xbf8c3f70}, // VM wait only
        {7,0x10080819}, // wrong word
        {8,0x879a0e0c}}) { // pair never killed
        c = e.code;
        c[w+offset] = value;
        reject(c,w*4);
    }
    c = e.code;
    c.insert(c.begin()+w+6,0x10080818); // consume before drain
    ++c[7];
    reject(c,w*4);
    c = e.code;
    c.insert(c.begin()+w+9,0x7e080218); // scalar read after pair kill
    ++c[7];
    reject(c,(w+9)*4);
    c = e.code;
    c.insert(c.begin()+w+10,0x7e080218); // no word survives the outer join
    reject(c,(w+10)*4);

    std::array<Word,16> users{};
    users[12] = 0x2000;
    users[13] = 16u<<16;
    users[14] = 3;
    users[15] = 0x4dfac;
    std::array<uint8_t,36> data{};
    Snapshot memory[]{{0x2000,data}};
    auto bind_draw = [&] { return archive_graphics::bind(stage.reads,users,memory); };
    auto invalid = [&](std::string_view reason) {
        try { bind_draw(); }
        catch (const Error& error) { check(error.reason == reason); return; }
        throw std::runtime_error("accepted stale direct prefix");
    };
    check(bind_draw().front().data.size() == 36);
    memory[0] = {0x201c,std::span(data).last(8)}; // pair alone cannot supply the prefix
    invalid("missing_range");
    memory[0] = {0x2000,std::span(data).first(35)};
    invalid("missing_range");
    memory[0] = {0x2000,data};
    users[14] = 2;
    invalid("buffer_bounds");
    users[14] = 3;
    users[12] = 0x3000;
    invalid("missing_range");
    memory[0] = {0x3000,data};
    check(bind_draw().front().data.size() == 36);
}
