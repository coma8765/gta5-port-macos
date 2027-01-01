#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>
#include <map>

using namespace archive_graphics;
using ps5::gpu::Word;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("mask pair control at line " + std::to_string(at.line()));
}

int main() {
    constexpr Word lgkm = 0xbf8cc07f, reject_all = 0x85ea807e;
    // Two direct owners. The pair on s28 covers exactly through byte 2279
    // in this positive control. Both exits skip the three independent MADs.
    const Code code{
        0xf4241a8e,0xfa0008e0,0xf430080c,0xfa000000,
        0xbeb0047e,0xbefe0a7e,lgkm,0x7e000280,
        0x7c080480,0x8ab06a30,0xbf840013,0xbefe0a30,
        0x7c080680,0x8ab06a30,0xbf84000f,0xbefe0a30,
        0xf4201a8e,0xfa0008e4,
        0xd5410004,0x04020100,0xd5410005,0x04020100,0xd5410006,0x04020100,
        lgkm,0x7e00026a,0xbefe0430,0xf800180f,0,0xbf810000,
        0xbefe0480,0xf8001c00,0,0xbf810000};
    std::array<uint8_t,2304> first{};
    std::array<uint8_t,80> second{};
    ps5::gpu::Snapshot memory[]{{0x2000,first},{0x4000,second}};
    const std::map<unsigned,Word> state{
        {0xa1c5,9},{0xa08f,15},{0xa08e,15},{0xa31c,(14u<<2) | (7u<<8)},
        {0xa318,1},{0xa390,0},{0xa3b0,0},{0xa1b3,0x302},{0xa1b4,0x302},{0xa1b6,0},
        {0x2c0b,1u<<27},{0x2c24,0x4000},{0x2c25,16u<<16},{0x2c26,5},{0x2c27,0x4dfac},
        {0x2c28,0x2000},{0x2c29,16u<<16},{0x2c2a,144},{0x2c2b,0x4dfac}};
    auto get = [&](unsigned reg) -> std::optional<Word> {
        if (state.contains(reg)) return state.at(reg);
        if (reg >= 0x2c0c && reg < 0x2c24) return 0;
        return {};
    };
    auto request = draw_pixel_request(get,{});
    request.resources(get,memory);
    auto lower = [&](const Code& words) {
        return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(words),request);
    };
    auto reject = [&](const Code& words, unsigned pc, std::string_view reason = "unsupported pixel operation") {
        try { lower(words); }
        catch (const std::runtime_error& e) {
            const std::string_view message(e.what());
            const auto where = " at byte " + std::to_string(pc);
            if (message.starts_with(reason) && (message.ends_with(where) || message.contains(where+" "))) return;
            throw;
        }
        throw std::runtime_error("accepted unsafe filtered word");
    };
    const auto stage = lower(code);
    check(stage.reads.size() == 2 && stage.reads[0].sgpr == 28 && stage.reads[1].sgpr == 24);
    check(stage.source.contains("p52 = p36 && !(p48)") &&
          stage.source.contains("p64 = p52 ? b28[569] : 0u") &&
          stage.source.contains("if (!p52) discard_fragment();"));
    auto verify = [&](const auto& plan, unsigned bytes) {
        const auto bound = archive_graphics::bind(plan.reads,request.users,request.memory);
        const auto view = std::ranges::find(bound,plan.reads[0].slot,&Bound::slot);
        check(bound.size() == 2 && view != bound.end() && view->data.size() == bytes);
    };
    verify(stage,2280);
    // Larger snapshots cannot enlarge a prefix. Exercise both sides of
    // the boundary and the lower address of the subsequent VCC replacement.
    for (unsigned offset : {2104u,2268u}) {
        auto bad = code;
        bad[1] = 0xfa000000 | offset;
        reject(bad,64);
        bad[17] = 0xfa000864;
        if (offset == 2104) reject(bad,64);
        else verify(lower(bad),offset+8);
    }
    auto bad = code;
    bad[1] = 0xfa000838;
    bad[16] = 0xf4201a8c; // s24 has [0,64), not the next word
    bad[17] = 0xfa000040;
    reject(bad,64);
    bad[17] -= 4;
    verify(lower(bad),2112);
    for (unsigned exit : {8u,12u}) {
        bad = code;
        bad[1] = 0xfa000838;
        bad[exit] = reject_all;
        const auto off = lower(bad);
        verify(off,2112);
        check(!off.source.contains("p64 =") && off.source.contains("discard_fragment"));
    }
    for (unsigned n : {19u,21u,23u}) {
        bad = code;
        bad[n] = (bad[n] & ~511u) | 106; // pending VCC low
        reject(bad,4*(n-1),"unsupported pixel scalar dataflow");
    }
    bad = code;
    bad[24] |= 0x100;
    reject(bad,100);
    bad = code;
    bad[26] = 0xbefe042e;
    reject(bad,104);
    // Even a covered first word cannot authorize a deferred sample.
    // The bias is the guarded value in v3, followed by coordinates in v4 and v5.
    bad = code;
    bad[25] = 0x7e06026a;
    bad.insert(bad.begin()+26,{0xf0940108,0x00400703,0xbf8c3f70});
    bad[10] += 3;
    bad[14] += 3;
    reject(bad,104);
    // A second load to VCC low can reuse the same prefix after the first
    // word has been consumed. Separate the destination and coverage checks.
    bad = code;
    bad.insert(bad.begin()+26,{0xf4201a8e,0xfa000864,lgkm,0x7e00026a});
    bad[10] += 4;
    bad[14] += 4;
    verify(lower(bad),2280);
    bad[26] = 0xf4201ace; // VCC high, same covered s28 word
    bad[29] = 0x7e00026b;
    reject(bad,104);
    bad[26] = 0xf4201a8c; // VCC low, first uncovered s24 word
    bad[27] = 0xfa000040;
    bad[29] = 0x7e00026a;
    reject(bad,104);
    request.verified_draw = false;
    reject(code,64,"unproven pixel scalar read path");
    request.verified_draw = true;
    memory[0].data = std::span(first).first(2279);
    try { lower(code); check(false); }
    catch (const ps5::gpu::Error& e) { check(std::string_view(e.reason) == "missing_range"); }
}
