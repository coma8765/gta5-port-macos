#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("signed quad control at line " + std::to_string(at.line()));
}

static void exercise(unsigned root, unsigned bias, bool terminal) {
    constexpr Word wait = 0xbf8cc07f;
    const Word base = root/2;
    // s32 = count, VCC_HI = count-1, s33 = 0. The pair and quad
    // remain pending across both skips. The loop's drain is unreachable.
    Code code{
        0x7e040280,0x7e060280,0xbe9c047e,
        0xf4200800 | base,0xfa00001c,wait,0x816bc120,0xbea10380,
        0xf4240780 | base,0xfa000010,0xf4280900 | base,0xfa000000,
        0xbf046b21,0xbf84000c,
        0x916a9f21,0x876a816a,0x816a6a21,0x916a816a,0x936a906a,
        0x816a806a | (bias<<8),0xf4280400 | base,0xd4000000,wait,
        0x7e040210,0x81218221,0xbf82fff2,
        0xbf042021,0xbf840004,0xf4241a80 | base,0xd4000000,wait,0x7e06026a};
    if (!terminal) code.insert(code.end(),{0xf4200a00 | base,0xfa000020,wait,0x7e040224});
    code.insert(code.end(),{0x5e000702,0x5e020702,0xbefe041c,0xf8001c0f,0x100,0xbf810000});

    std::map<unsigned,Word> regs{
        {0xa1c5,4},{0xa08f,15},{0xa08e,15},{0xa31c,(14u<<2)|(7u<<8)},
        {0xa318,1},{0xa390,0},{0xa3b0,0},{0xa1b3,0},{0xa1b4,0},{0xa1b6,0},
        {0x2c0b,(root+4)<<1}};
    for (unsigned j = 0; j < root; ++j) regs[0x2c0c+j] = 0;
    Word descriptor[]{0x2000,16u<<16,3,0x4dfac};
    for (unsigned j = 0; j < 4; ++j) regs[0x2c0c+root+j] = descriptor[j];
    auto get = [&](unsigned reg) -> std::optional<Word> {
        if (regs.contains(reg)) return regs.at(reg);
        return {};
    };
    auto request = draw_pixel_request(get,{});
    Word data[12]{};
    const unsigned bytes = terminal ? 32 : 36;
    Snapshot memory[]{{0x2000,{reinterpret_cast<const uint8_t*>(data),bytes}}};
    request.resources(get,memory);
    auto lower = [&](const Code& words) {
        return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(words),request);
    };
    auto reject = [&](const Code& words) {
        try { lower(words); }
        catch (const std::runtime_error&) { return; }
        catch (const Error&) { return; }
        check(false);
    };
    const auto stage = lower(code);
    check(stage.specialized() && stage.reads.size() == (terminal ? 3 : 4) &&
          stage.reads.controls.size() == 1 && stage.reads.controls[0].signed_empty &&
          !stage.source.contains("r92 =") && !stage.source.contains("r124 ="));
    for (const auto& r : stage.reads) check(r.prefix() && r.sgpr == root);
    auto bind_stage = [&] { return archive_graphics::bind(stage.reads,request.users,memory); };
    for (Word bits : {0u,~0u,0x80000001u}) {
        data[7] = bits;
        check(lower(code).specialized() && bind_stage().front().data.size() == bytes);
    }
    for (Word bits : {1u,2u,0x7fffffffu,0x80000000u}) {
        data[7] = bits;
        reject(code);
        try { bind_stage(); check(false); }
        catch (const Error& e) { check(std::string_view(e.reason) == "stale_scalar_predicate"); }
    }
    data[7] = 0;
    memory[0].data = memory[0].data.first(bytes-1);
    try { bind_stage(); check(false); }
    catch (const Error& e) { check(std::string_view(e.reason) == "missing_range"); }
    memory[0].data = {reinterpret_cast<const uint8_t*>(data),bytes};
    request.verified_draw = false;
    reject(code);
    request.verified_draw = true;
    for (auto [index,value] : std::initializer_list<std::pair<unsigned,Word>>{
        {5,wait | 0x100}, {6,0x816bc220}, {7,0xbea10381}, {8,0xf4240780}, {12,0xbf0a6b21},
        {14,0x916a9f20}, {19,0x816aa06b}, {20,0xf4280400}, {21,0xd6000000},
        {22,wait | 0x100}, {26,0xbf042221}, {27,0xbf850004}}) {
        auto bad = code;
        bad[index] = value;
        reject(bad);
    }
    auto bad = code;
    if (terminal) {
        bad[32] = 0x5e000724; // pack cannot consume outstanding s36
        reject(bad);
        bad = code;
        bad.insert(bad.begin()+34,0xbf800000); // unverified terminal shape
        reject(bad);
        bad = code;
    }
    bad.insert(bad.begin()+32,0x7e040224); // cannot borrow the skipped wait
    reject(bad);
}

int main() {
    exercise(12,32,true);
    exercise(24,48,false);
    return 0;
}
