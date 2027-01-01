#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using Code = std::vector<uint32_t>;

static auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

static void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("sibling word mismatch at line "+std::to_string(site.line()));
}

int main() {
    // Two sibling image issues inside a mask union. The common word is
    // outside the union but inside the original varying EXECZ arm.
    Code code{
        0xf4200a06,0xfa000020,0xbf8cc07f,0x7e080280,0x7e0a0280,
        0x7d840480,0xbe96246a,0xbf880000,
        0xf4240606,0xfa000008,0xbf8cc07f,
        0x7e140302,0x7e200303,0x7e100218,0x7e120219,
        0x7c0210f9,0x06269a0a,0x7c0212f9,0x06269810,0x88ea181a,
        0xbe9c246a,0xbf88002f,
        0x7e26030a,0xbeea241a,0xbf880006,
        0x1e001410,0x20020011,0x1e001410,0x20000011,
        0xf09c0808,0x00401300,0xbefe046a,
        0x7e280310,0xbeea2418,0xbf880006,
        0x1e002010,0x20020011,0x1e002010,0x20000011,
        0xf09c0808,0x00401400,0xbefe046a,
        0xbe9803ff,0x41000000,0xbf8c3f70,0x7e080313,0x7e0a0314};
    code.resize(69,0x7e080313);
    code.push_back(0xbefe041c);
    const auto word = code.size();
    code.insert(code.end(),{0xf4200606,0xfa000018,0x7c0c04f9,0x06068c0a,
                            0x7c0210f9,0x06268e0a});
    code.resize(word+16,0x10081108);
    code.insert(code.end(),{0xbf8cc07f,0x10021018});
    code.resize(word+31,0x10080301);
    code.push_back(0x87980e1a);
    code[7] |= code.size()-8;
    code.insert(code.end(),{0xbefe0416,0xf800180f,0x05040504,0xbf810000});
    const auto stage = lower(code);
    const auto& source = stage.source;
    check(stage.reads.size()==1 && stage.reads[0].prefix() && stage.reads[0].sgpr==12 &&
          stage.reads[0].offset==32 && stage.reads[0].bytes==4);
    check(source.contains("p280 = p20 ? b12[6] : 0u;"));
    check(source.contains("r348 = as_type<uint>(as_type<float>(p280) * as_type<float>(r52))"));
    check(source.contains("join408_4 = p20 ? r400 : r12;"));
    check(source.contains("join276_5_80 = p76 ? r184 : r16;"));
    check(source.contains("join408_5 = p20 ? join276_5_80 : r16;"));

    // A uniform outer bypass issues neither the image requests nor the
    // projected scalar word. Both fallback VGPRs survive.
    auto skip = code;
    skip[6] = 0xbe962480;
    const auto off = lower(skip);
    check(off.reads.size()==1 && off.samples.empty() && !off.source.contains("p280"));
    check(off.source.contains("uint4(r12, r16, r12, r16)"));

    // The same prefix must be sufficient on both paths. Rebinding
    // changes the visible word without baking it into the stage.
    using namespace ps5::gpu;
    std::array<Word,16> users{};
    users[13] = 16u<<16;
    users[14] = 3;
    users[15] = 0x4dfac;
    std::array<uint8_t,36> a{}, b{};
    a[24]=1;
    b[24]=2;
    Snapshot memory[]{{0x1000,a},{0x2000,b}};
    for (Word base : {0x1000u,0x2000u}) {
        users[12]=base;
        for (const auto* s : {&stage,&off}) {
            const auto bound = archive_graphics::bind(s->reads,users,memory);
            check(bound.size()==1 && bound.front().slot==12 && bound.front().data.size()==36 &&
                  bound.front().data[24]==base/0x1000);
        }
    }
    // The last mandatory DWORD alone cannot back the prefix.
    Snapshot partial[]{{0x2020,std::span(b).last(4)}};
    try { (void)archive_graphics::bind(stage.reads,users,partial); check(false); }
    catch (const Error& e) { check(std::string_view(e.reason)=="missing_range"); }

    auto reject = [&](unsigned index, Word value) {
        auto bad = code;
        bad[index]=value;
        try { (void)lower(bad); }
        catch (const std::runtime_error& e) {
            if (!std::string_view(e.what()).contains("at byte")) throw;
            return;
        }
        throw std::runtime_error("accepted mutation "+std::to_string(index));
    };
    reject(1,0xfa000014); // covers the earlier pair only
    reject(44,0xbf8c3f71); // sibling image still pending
    reject(47,0xbe8c0380); // s12 changed before issue
    reject(word-1,0xbefe041a);
    reject(word,0xf4200604); // different descriptor
    reject(word,0xf4200706); // different destination
    reject(word+1,0xfa00001c);
    reject(word+3,0x0606980a); // mask overwrites pending s24
    reject(word+6,0x10081018); // premature consumer
    reject(word+16,0xbf8cc17f);
    reject(word+17,0x10021019); // high word
    reject(word+18,0xbf081880); // scalar vote from projected word
    reject(word+31,0x879a0e1a); // missing kill
}
