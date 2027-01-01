#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("filtered quad mismatch at " + std::to_string(at.line()));
}

using Code = std::vector<Word>;
enum class UV { fresh, exact, split, rebuilt };

static void exercise(unsigned filters, unsigned selected, UV mode, bool varying = false) {
    // A single covered lane expands to four. The other three have neither
    // the old U nor its P1 intermediate. V always has both phases in WQM.
    constexpr Word p1 = 0xc8180000, p2 = 0xc8190001;
    Code words{0xbefc030c,0xbe98047e};
    if (mode != UV::fresh) words.push_back(p1);
    if (mode == UV::exact || mode == UV::rebuilt) words.push_back(p2);
    words.push_back(0xbefe0a7e);
    for (unsigned n = 0; n < filters; ++n) {
        // XOR cancels the compare. A varying second rejection cannot
        // inherit the first filter's proof even after quad expansion.
        const Word vote = varying && n == 1 ? 0x7d840680 : 0x89ea6a6a;
        words.insert(words.end(),{0x7d840480,vote,0x8a986a18,0xbf840000,0xbefe0a18});
    }
    if (mode == UV::fresh || mode == UV::rebuilt) words.push_back(p1);
    if (mode != UV::exact) words.push_back(p2);
    words.insert(words.end(),{0xc81c0100,0xc81d0101,0xc8200000,0xc8240100,0xc8210001,0xc8250101});
    const unsigned start = words.size()*4;
    for (unsigned n = 0; n < 3; ++n) {
        const Word uv = n == selected ? 6 : 8;
        words.insert(words.end(),{0xf0800108,0x00400200u + (n << 8) + uv});
    }
    words.insert(words.end(),{0xbf8c3f70,0xbefe0418,0xf800180f,0x02020202,0xbf810000});
    for (unsigned j = 0; j < words.size(); ++j)
        if (words[j] == 0xbf840000) words[j] += words.size()-j-1;
    words.insert(words.end(),{0xbefe0480,0xf8001c00,0,0xbf810000});

    const auto program = ShaderRecompiler::RdnaInstructionDecoder{}.Decode(words);
    if (varying || mode == UV::exact || mode == UV::split) {
        const auto pc = start + (varying ? 0 : 8*selected);
        try { pixel_msl(program); }
        catch (const std::runtime_error& e) {
            check(std::string_view(e.what()).contains("at byte " + std::to_string(pc) + " "));
            return;
        }
        throw std::runtime_error("accepted incomplete helper input");
    }
    const auto stage = pixel_msl(program);
    check(stage.samples.size() == 1);
    const auto discard = stage.source.find("discard_fragment");
    check(discard != std::string::npos);
    size_t pos = 0;
    for (unsigned n = 0; n < 3; ++n) {
        pos = stage.source.find("image0.sample",pos);
        check(pos < discard);
        ++pos;
    }
}

// The first narrowed write can occur after both full-quad interpolations.
// A write outside the pair preserves them. A write to either member loses
// the proof, even after the inner EXEC restore.
static void narrowed_write(unsigned dst) {
    const Word words[]{
        0xbefc030c,0xbe98047e,0xbefe0a7e,
        0xc8180000,0xc81c0100,0xc8190001,0xc81d0101, // UV in v6:v7
        0x7d840480,0xbe94246a,0xbf880001,0x7e000280u | (dst << 17),0xbefe0414,
        0x7d840480,0x89ea6a6a,0x8a986a18,0xbf840008,0xbefe0a18,
        0xf0800108,0x00400206,0xbf8c3f70,0xbefe0418,
        0xf800180f,0x02020202,0xbf810000,0xbefe0480,0xf8001c00,0,0xbf810000};
    const auto program = ShaderRecompiler::RdnaInstructionDecoder{}.Decode(words);
    if (dst == 10) {
        const auto stage = pixel_msl(program);
        check(stage.samples.size() == 1 && stage.source.contains("image0.sample"));
        return;
    }
    try { pixel_msl(program); }
    catch (const std::runtime_error& e) {
        check(std::string_view(e.what()).contains("at byte 68 "));
        return;
    }
    throw std::runtime_error("accepted partially overwritten coordinates");
}

int main() {
    for (unsigned dst : {10u,6u,7u}) narrowed_write(dst);
    for (unsigned filters : {1u,2u})
        for (unsigned sample = 0; sample < 3; ++sample)
            for (auto mode : {UV::fresh,UV::exact,UV::split,UV::rebuilt})
                exercise(filters,sample,mode);
    exercise(2,2,UV::fresh,true);
}
