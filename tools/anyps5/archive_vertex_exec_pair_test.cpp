#include "archive_vertex.hpp"
#include <iostream>

namespace {
using Code = std::vector<uint32_t>;
using namespace archive_graphics;
constexpr uint32_t wait_all = 0xbf8cc07f, quad = 0xf4280104, wide = 0xf4300404;
constexpr uint32_t high = 0xfa000060, low = 0xfa000020;

// Two outstanding reads per arm. Both use the same direct view as the
// unconditional quad. Only the last component of each load is consumed.
Code program(bool reverse) {
    Code code{
        0x8714ff03,255,0x9395ff03,0x80008,0x8f168c15,0x887c1416,0xbf900009,
        0x819615c0,0x90fe16c1,0xf8000941,0,0xbf8cff0f,0x819614c0,0x90fe16c1,
        quad,high,wait_all,0x7c020a80, // varying predicate
        0xbf088004,0xbf840013,         // scalar bypass to export
        0xbea0246a,0xbf880007          // save EXEC, skip to complement
    };
    auto arm = [&](bool swap) {
        if (swap) code.insert(code.end(),{wide,low,quad,high});
        else code.insert(code.end(),{quad,high,wide,low});
        code.push_back(wait_all);
        code.push_back(swap ? 0x7e0a021f : 0x7e0a0207);
        code.push_back(swap ? 0x7e100207 : 0x7e10021f);
    };
    arm(reverse);
    code.insert(code.end(),{0x8afe7e20,0xbf880007});
    arm(!reverse);
    code.insert(code.end(),{0xbefe0420,0xf80008cf,0x08050805,0xbf810000});
    return code;
}

MetalStage translate(const Code& code) {
    return vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}
// Follow the generated SSA definitions without assuming register numbers.
std::string result(const std::string& source, const std::string& expression) {
    const auto at = source.find(" = " + expression + ";");
    const auto start = source.rfind("uint ",at);
    if (at == std::string::npos || start == std::string::npos)
        throw std::runtime_error("missing definition of " + expression);
    return source.substr(start+5,at-start-5);
}

void reject(const Code& code, unsigned index) {
    try {
        (void)translate(code);
    } catch (const std::runtime_error& error) {
        if (std::string(error.what()).contains("at byte " + std::to_string(index*4) + " ")) return;
        throw;
    }
    throw std::runtime_error("accepted invalid arm at word " + std::to_string(index));
}

void split(bool reverse) {
    const auto code = program(reverse);
    const auto stage = translate(code);
    if (stage.reads.size() != 1 || stage.reads[0].offset != 96 || stage.reads[0].bytes != 16)
        throw std::runtime_error("expanded outer binding");
    const std::string guard = "(b0[24] > 0u)";
    const std::string lane = "(rdna_compare(0u, id, 1u))";
    const auto opposite = "(!" + lane + ")";
    auto use = [&](const std::string& mask, bool last) {
        auto word = result(stage.source,"(" + guard + " && " + mask + ") ? b0[" +
                           (last ? "27" : "23") + "] : 0u");
        return result(stage.source,word);
    };
    for (bool second : {false,true}) {
        auto first_value = use(lane,second == reverse);
        auto other_value = use(opposite,second != reverse);
        auto joined = result(stage.source,opposite + " ? " + other_value + " : " + first_value);
        auto value = result(stage.source,guard + " ? " + joined + (second ? " : inst" : " : id"));
        if (!stage.source.contains("as_type<float>(" + value + ")"))
            throw std::runtime_error("lost arm output");
    }
    auto short_view = code;
    short_view[15] -= 4; // covers the wide read, misses the last quad word
    reject(short_view,reverse ? 24 : 22);
    for (unsigned start : {22u,31u}) {
        const unsigned wide_at = code[start] == wide ? start : start+2;
        auto bad = code;
        bad[wide_at+1] += 20; // wide read alone exceeds the prefix
        reject(bad,wide_at);
        bad = code;
        bad[wide_at] += 4u << 6; // last four words overlap the saved pair
        reject(bad,21);
        bad = code;
        bad[start+4] |= 0x100; // one outstanding, retirement order unknown
        reject(bad,start+5);
        for (unsigned consumer : {5u,6u}) {
            bad = code;
            std::swap(bad[start+4],bad[start+consumer]);
            reject(bad,start+4);
        }
    }
}

void uniform(bool first) {
    auto code = program(first);
    code[17] = first ? 0xbf068080 : 0xbf068180;
    code[18] = 0x8594807e; // select EXEC or zero into s20:21
    code[20] = 0xbea02414;
    code.erase(code.begin()+19); // no outer branch
    const unsigned skipped = first ? 30 : 21;
    code[skipped] ^= 4; // absent descriptor on both skipped requests
    code[skipped+2] ^= 4;
    const auto stage = translate(code);
    if (stage.reads.size() != 3 ||
        !std::ranges::all_of(stage.reads,[](const Read& r) { return r.sgpr == 0; }))
        throw std::runtime_error("skipped requests affected binding");
    auto bad = code;
    bad[skipped+5] = 0xbea10381; // saved high word, even on the skipped side
    reject(bad,20);
    bad[skipped+5] = 0xbf820001; // escape
    reject(bad,20);
    bad = code;
    bad[37] ^= 2; // restore another pair
    reject(bad,20);
}
}

int main() {
    for (bool reverse : {false,true}) {
        split(reverse);
        uniform(reverse);
    }
    std::cout << "Complementary EXEC load controls passed\n";
}
