// Generated CPU controls for #2433. Repeating a varying partition does
// not turn the larger of its two binding prefixes into a mandatory read.
#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

namespace {
using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;
constexpr Word drain = 0xbf8cc07f, load = 0xf4201a8e;

void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("EXEC tail control at line " + std::to_string(at.line()));
}

auto lower(const Code& code) {
    return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code));
}

void reject(const Code& code, unsigned index) {
    try { (void)lower(code); }
    catch (const std::runtime_error& e) {
        const auto pc = "at byte " + std::to_string(4*index);
        const std::string_view message(e.what());
        if (message.ends_with(pc) || message.contains(pc+" ")) return;
        throw;
    }
    throw std::runtime_error("accepted unproved complementary word");
}

Code generate(Word root, Word end) {
    // Save exact EXEC, expand to whole quads, then partition twice.
    // The separate mandatory read at end-4 can belong to another root.
    Code code{0xf420098e,0xfa000000,0xf4200a00u | (root >> 1),0xfa000000u | (end-4),
              drain,0xbea4047e,0xbefe0a7e,0x7e000302,0x7e020280};
    for (Word pair : {10u,8u}) {
        const Word save = 0xbe80246au | (pair << 16);
        const Word restore = 0xbefe0400u | pair;
        code.insert(code.end(),{
            0x7d840480,save,0xbf880004,load,0xfa000010,drain,0x7e00026a,restore,
            0x7c080026,save,0xbf880004,load,0xfa000014,drain,0x7e02026a,
            0x8afe7e00u | pair,0xbf880004,load,0xfa000018,drain,0x7e02026a,restore});
    }
    code.insert(code.end(),{0xbefe0424,0xf800180f,0x01000100,0xbf810000});
    return code;
}
}

int main() {
    // The two smaller arms end at 24. Either complement needs [24,28).
    reject(generate(28,24),26);
    reject(generate(24,32),26);
    auto second = generate(28,24);
    second[27] -= 4;
    reject(second,48);

    const auto code = generate(28,28);
    const auto stage = lower(code);
    check(stage.reads.size() == 2 && stage.reads[1].prefix() && stage.reads[1].sgpr == 28 &&
          stage.reads[1].offset == 24 && stage.reads[1].bytes == 4);
    for (unsigned pc : {68u,156u}) {
        auto name = [](unsigned p) { return "p" + std::to_string(p); };
        check(stage.source.contains(name(pc+12)+" = "+name(pc)+" ? b28[5] : 0u;"));
        check(stage.source.contains(name(pc+36)+" = !"+name(pc)+" ? b28[6] : 0u;"));
        check(stage.source.contains("join"+std::to_string(pc+52)+"_1 = !"+name(pc)+
              " ? r"+std::to_string(pc+48)+" : r"+std::to_string(pc+24)+";"));
    }
    for (unsigned start : {9u,31u}) {
        for (auto [offset,value] : std::initializer_list<std::pair<unsigned,Word>>{
                 {16,0xbf880003}, {17,load-2}, {19,0xbf8c3f70}, {20,0x7e02026b}}) {
            auto bad = code;
            bad[start+offset] = value;
            reject(bad,start+(offset == 16 ? 16 : 17));
        }
    }
    std::array<Word,32> users{};
    users[28] = 0x1000;
    users[29] = 16u << 16;
    users[30] = 2;
    users[31] = 0x4dfac;
    std::array<uint8_t,28> bytes{};
    auto bind_size = [&](const auto& s, unsigned n) {
        Snapshot memory[]{{0x1000,std::span(bytes).first(n)}};
        return archive_graphics::bind(s.reads,users,memory).at(0).data.size();
    };
    check(bind_size(stage,28) == 28);
    auto common = generate(28,4);
    common[27] -= 4;
    common[49] -= 4;
    check(bind_size(lower(common),24) == 24);
    for (unsigned size : {24u,27u}) {
        try { (void)bind_size(stage,size); }
        catch (const Error& e) {
            check(std::string_view(e.reason) == "missing_range");
            continue;
        }
        throw std::runtime_error("accepted truncated tail");
    }
}
