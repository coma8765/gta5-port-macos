#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("saved VCC word mismatch at line " + std::to_string(site.line()));
}

static void exercise(unsigned base) {
    const Word load = 0xf4201a80u | base/2;
    constexpr Word wait = 0xbf8cc07f;
    // The mandatory prefix ends at 32. The vote at +4 can skip the
    // entire extension through byte 44, including its wait and VGPR write.
    const Code code{
        0xbeac047e,0xbefe0a7e,0x7e0002f2,0x7e020280,0x7e0402f2,
        0xf4200a00u | base/2,0xfa00001c,load,0xfa000004,wait,
        0xbf076a80,0x100000f2,0x85a8807e,0xbeea0428,
        0x100202f2,0xbea403ff,0x3f800000,0xbf87000a,
        0xbeeb03ff,0x3f800000,load,0xfa000028,
        0x1004046b,0xbeeb03ff,0x40000000,wait,
        0x100000f9,0x1686866a,
        0xbefe042c,0xf800180f,0x02020100,0xbf810000};
    std::array<Word,12> data{};
    data[10] = 0x3f000000;
    Snapshot memory[]{ {0x2000,{reinterpret_cast<const uint8_t*>(data.data()),sizeof(data)}} };
    const auto bytes = memory[0].data;
    const std::map<unsigned,Word> regs{
        {0xa1c5,9},{0xa08f,15},{0xa08e,15},{0xa31c,(14u<<2)|(7u<<8)},
        {0xa318,1},{0xa390,0},{0xa3b0,0},{0xa1b3,0},{0xa1b4,0},{0xa1b6,0}};
    auto draw = draw_pixel_request([&](unsigned reg) -> std::optional<Word> {
        if (regs.contains(reg)) return regs.at(reg);
        return {};
    },{});
    draw.users.resize(base+4);
    draw.users[base] = 0x2000;
    draw.users[base+1] = 16u<<16;
    draw.users[base+2] = 3;
    draw.users[base+3] = 0x4dfac;
    draw.memory = memory;
    auto lower = [&](const Code& words) {
        return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(words),draw);
    };
    auto reject = [&](const Code& bad) {
        try { lower(bad); }
        catch (const std::runtime_error&) { return; }
        catch (const Error&) { return; }
        throw std::runtime_error("accepted unproven saved VCC word");
    };
    for (Word vote : {0u,1u,0x80000000u,0x7fc00000u,0xffffffffu}) {
        const bool skip = vote != 0;
        data[1] = vote;
        data[0] = data[7] = !skip;
        memory[0].data = bytes.first(skip ? 32 : 44);
        const auto stage = lower(code);
        check(stage.specialized() && stage.reads.size() == (skip ? 2 : 3));
        const auto& source = stage.reads[1];
        check(source.offset == 4 && source.predicate && source.predicate->expected == skip &&
              source.predicate->op == ScalarCompare::direct_u32_gt_zero);
        check(stage.source.contains(skip ? "uint4(r44, r56, r16, r16)" : "uint4(r104, r56, r88, r88)"));
        auto bind_stage = [&]{ return archive_graphics::bind(stage.reads,draw.users,draw.memory); };
        const auto bound = bind_stage();
        check(bound.size() == 1 && bound.front().data.size() == (skip ? 32 : 44));
        draw.users[base+2] = 2; // enough for the vote, not the extension
        if (skip) check(bind_stage().size() == 1);
        else {
            try { bind_stage(); check(false); }
            catch (const Error& e) { check(std::string_view(e.reason) == "buffer_bounds"); }
        }
        draw.users[base+2] = 3;
        data[0] ^= 1;
        data[7] ^= 1;
        check(bind_stage().size() == 1);
        data[1] = !skip;
        try { bind_stage(); check(false); }
        catch (const Error& e) { check(std::string_view(e.reason) == "stale_scalar_predicate"); }
        data[1] = vote;
        memory[0].data = bytes.first(skip ? 31 : 43);
        try { bind_stage(); check(false); }
        catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); }
    }
    memory[0].data = bytes;
    data[1] = 0;
    auto mutate = [&](unsigned n, Word bits) {
        auto bad = code;
        bad[n] = bits;
        reject(bad);
    };
    mutate(9,wait+0x100);
    mutate(10,0xbf066a80); // equality reverses the vote
    mutate(12,0x85a87e80); // reversed EXEC and zero
    mutate(13,0xbeea042a);
    mutate(15,0xbea803ff); // stale saved pair
    mutate(15,0xbeeb03ff); // VCC_HI overwritten
    mutate(17,0xbf86000a); // wrong branch polarity
    mutate(17,0xbf870009); // target in the middle of the consumer
    mutate(20,load+2); // different descriptor
    mutate(15,0xbe8003ffu | base<<16); // clobber the descriptor before the vote
    mutate(25,wait+0x100);
    mutate(22,0x1004046a); // premature use
    data[1] = 1;
    mutate(25,wait+0x100); // even a skipped arm must match the proven shape
    mutate(17,0xbf870008); // target before the sole consumer
    memory[0].data = bytes.first(7);
    reject(code);
    memory[0].data = bytes;
    draw.verified_draw = false;
    reject(code);
    draw.verified_draw = true;
    draw.linked = false;
    reject(code);
    draw.linked = true;
    draw.memory = {};
    reject(code);
}

int main() {
    exercise(12);
    exercise(24);
}
