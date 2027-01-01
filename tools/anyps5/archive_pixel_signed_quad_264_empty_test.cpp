#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("empty signed quad at line " + std::to_string(at.line()));
}

int main() {
    constexpr Word wait = 0xbf8cc07f;
    // The signed count at +12 is independent of the mandatory quad at
    // +32. No lane requires the indexed issue when the wave takes SCC0.
    const Code code{
        0xbe9c047e,0xbefe0a7e,0xbeeb0382,
        0xf4280504,0xfa000020,wait,0x7e040214,0x7e060215,
        0xf4200784,0xfa00000c,wait,0xbf041e6b,0xbf84000b,
        0x916a9f6b,0x876a816a,0x816a6a6b,0x916a816a,0x816b826b,0x936a906a,
        0xf4280404,0xd4000000,wait,0x7e040213,0xbf82fff2,
        0x5e000702,0xd52f0001,0x0001e502,0xbefe041c,0xf8001c0f,0x100,0xbf810000};
    std::map<unsigned,Word> regs{
        {0xa1c5,4},{0xa08f,15},{0xa08e,15},{0xa31c,(14u<<2)|(7u<<8)},
        {0xa318,1},{0xa390,0},{0xa3b0,0},{0xa1b3,0},{0xa1b4,0},{0xa1b6,0},
        {0x2c0b,24},{0x2c14,0x2000},{0x2c15,16u<<16},{0x2c16,3},{0x2c17,0x4dfac}};
    for (unsigned j = 0; j < 8; ++j) regs[0x2c0c+j] = 0;
    auto get = [&](unsigned reg) -> std::optional<Word> {
        if (regs.contains(reg)) return regs.at(reg);
        return {};
    };
    auto request = draw_pixel_request(get,{});
    std::array<Word,12> initial{}, moved{};
    auto bytes = [](const auto& data) {
        return std::span(reinterpret_cast<const uint8_t*>(data.data()),sizeof(data));
    };
    Snapshot memory[]{{0x2000,bytes(initial)},{0x3000,bytes(moved)}};
    request.resources(get,memory);
    auto lower = [&](const Code& words) {
        return pixel_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(words),request);
    };
    auto reject = [&](const Code& words) {
        try { lower(words); }
        catch (const std::runtime_error&) { return; }
        catch (const Error&) { return; }
        throw std::runtime_error("unexpected signed quad specialization");
    };
    const auto stage = lower(code);
    check(stage.specialized() && stage.reads.size() == 2 && stage.reads.controls.size() == 1);
    check(stage.reads.controls.front().signed_quad_264_empty &&
          stage.reads.controls.front().source.value == 1);
    check(stage.reads[0].prefix() && stage.reads[0].offset == 32 && stage.reads[0].bytes == 16 &&
          stage.reads[1].prefix() && stage.reads[1].offset == 12 && stage.reads[1].bytes == 4);
    check(stage.source.contains("r96 = pack_rtz(r24) | (pack_rtz(r28) << 16)") &&
          stage.source.contains("r100 = pack_rtz(r24)") &&
          !stage.source.contains("r88 =") && !stage.source.contains("s68 ="));
    check(stage.source.contains("as_type<half2>(r96)") &&
          stage.source.contains("as_type<half2>(r100)"));
    auto bind = [&] { return archive_graphics::bind(stage.reads,request.users,memory); };
    auto fails = [&](std::string_view reason) {
        try { bind(); }
        catch (const Error& e) { check(reason == e.reason); return; }
        throw std::runtime_error("accepted invalid signed count binding");
    };
    for (Word count : {0x80000000u,0x80000001u,~0u,0u,1u,2u}) {
        initial[3] = count;
        check(lower(code).specialized() && bind().front().data.size() == 48);
    }
    for (Word count : {3u,4u,0x7ffffffeu,0x7fffffffu}) {
        initial[3] = count;
        try { lower(code); check(false); }
        catch (const std::runtime_error& e) {
            check(std::string_view(e.what()).contains("unproven pixel scalar read path at byte 76"));
        }
        fails("stale_scalar_predicate");
    }
    // The descriptor can be rebound. Recheck the new allocation even
    // if the original count still satisfies the specialization.
    initial[3] = 2;
    request.users[8] = 0x3000;
    moved[3] = 3;
    fails("stale_scalar_predicate");
    moved[3] = 1;
    check(bind().front().data.data() == bytes(moved).data());
    memory[1].data = bytes(moved).first(47);
    fails("missing_range");
    memory[1].data = bytes(moved).first(15);
    fails("missing_range");
    memory[1].data = bytes(moved);
    request.memory = {};
    reject(code);
    request.memory = memory;
    request.verified_draw = false;
    reject(code);
    request.verified_draw = true;
    for (auto [index,value] : std::initializer_list<std::pair<unsigned,Word>>{
        {2,0xbeeb0381},{10,wait | 0x100},{11,0xbf0a1e6b},{12,0xbf85000b},
        {13,0x916a9f1e},{17,0x816b816b},{18,0x936a906b},{19,0xf4280400},
        {20,0xd6000000},{21,wait | 0x100},{23,0xbf82fff3},{27,0xbefe041a}}) {
        auto bad = code;
        bad[index] = value;
        reject(bad);
    }
}
