#include "archive_pixel.hpp"
#include "archive_sample_view.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <source_location>

using namespace archive_graphics;
using namespace ps5::gpu;
using Code = std::vector<Word>;

static void check(bool ok, std::source_location at = std::source_location::current()) {
    if (!ok) throw std::runtime_error("signed empty eight at line " + std::to_string(at.line()));
}

static void exercise(unsigned root, bool sample) {
    constexpr Word wait = 0xbf8cc07f;
    const Word base = root/2;
    // s32 holds the count, s33 its wrapped predecessor and s34 the seed.
    // The high payload starts beyond the mandatory 32-byte prefix.
    Code code{0x7e100280,0x7e120280,0x7e040280,0x7e060280,0xbea8047e,
              0xf4200800 | base,0xfa00001c,wait,0x8121c120,0xbea20380,
              0xbf042122,0xbf84000f};
    auto block = [&](Word high, Word low) {
        code.insert(code.end(),{0x916a9f22,0x936b9022,0x876a816a,0x816a6a22,
                    0x916a816a,0xb7eb0040,0x936a906a,high | base,0xd6000000,
                    low | base,0xd4000000,wait,0x7e040230});
    };
    block(0xf42c0c00,0xf4280e00);
    code.insert(code.end(),{0x81228222,0xbf82ffef,0xbf042022,0xbf84000d});
    block(0xf4280c00,0xf4241a80);
    if (sample) code.insert(code.end(),{0xf09c0f08,0x00a20408,0xbf8c3f70,0x06040802});
    code.insert(code.end(),{0x5e000702,0x5e020702,0xbefe0428,0xf8001c0f,0x100,0xbf810000});

    std::map<unsigned,Word> regs{
        {0xa1c5,4},{0xa08f,15},{0xa08e,15},{0xa31c,(14u<<2)|(7u<<8)},
        {0xa318,1},{0xa390,0},{0xa3b0,0},{0xa1b3,0},{0xa1b4,0},{0xa1b6,0},
        {0x2c0b,(root+4)<<1}};
    for (unsigned n = 0; n < root; ++n) regs[0x2c0c+n] = 0;
    Word descriptor[]{0x2000,16u<<16,2,0x4dfac};
    for (unsigned n = 0; n < 4; ++n) regs[0x2c0c+root+n] = descriptor[n];
    if (sample) {
        Word view[]{0x90,0x43800000,0x80004000,0x90000fac,63,0,0,0};
        for (unsigned n = 0; n < 8; ++n) regs[0x2c0c+8+n] = view[n];
        regs[0x2c0c+20] = 0x92;
    }
    auto get = [&](unsigned reg) -> std::optional<Word> {
        if (regs.contains(reg)) return regs.at(reg);
        return {};
    };
    auto request = draw_pixel_request(get,{});
    Word data[8]{};
    uint8_t image[512]{};
    Snapshot memory[]{{0x2000,{reinterpret_cast<const uint8_t*>(data),sizeof(data)}},{0x9000,image}};
    request.resources(get,std::span(memory).first(1+sample));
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
    check(stage.reads.controls.size() == 1 && stage.reads.controls[0].signed_empty &&
          stage.reads.size() == 1 && stage.reads[0].sgpr == root && stage.reads[0].prefix() &&
          stage.reads[0].offset == 28 && stage.reads[0].bytes == 4 &&
          !stage.source.contains("r96 =") && !stage.source.contains("r164 =") &&
          stage.samples.size() == sample);
    if (sample) check(stage.samples[0] == Sample{{-1,8},{-1,20}});
    auto bind_stage = [&] {
        const auto buffers = archive_graphics::bind(stage.reads,request.users,request.memory);
        check(buffers.size() == 1 && buffers[0].data.size() == sizeof(data));
        for (const auto& s : stage.samples)
            check(resolve_sample(s,stage.reads,buffers,request.users,request.memory).image.address == 0x9000);
    };
    auto fails = [&](std::string_view reason) {
        try { bind_stage(); }
        catch (const Error& e) { check(reason == e.reason); return; }
        check(false);
    };
    for (Word count : {0u,~0u,0x80000001u}) {
        data[7] = count;
        check(lower(code).specialized());
        bind_stage();
    }
    for (Word count : {1u,2u,0x10000000u,0x7fffffffu,0x80000000u}) {
        data[7] = count;
        reject(code);
        fails("stale_scalar_predicate");
    }
    data[7] = 0;
    memory[0].data = memory[0].data.first(31);
    reject(code);
    fails("missing_range");
    memory[0].data = {reinterpret_cast<const uint8_t*>(data),sizeof(data)};
    if (sample) {
        memory[1].data = std::span(image).first(511);
        fails("missing_range");
        memory[1].data = image;
        auto bad = code;
        bad[44] = 0xbf8c3f71; // the skipped drains cannot retire the surviving sample
        reject(bad);
    }
    request.verified_draw = false;
    reject(code);
    request.verified_draw = true;
    for (auto [n,value] : std::initializer_list<std::pair<unsigned,Word>>{
        {7,wait | 0x100}, {8,0x8121c220}, {9,0xbea20381}, {10,0xbf0a2122},
        {13,0x936b9021}, {17,0xb7ebfff0}, {20,0xd4000000}, {21,0xf4280e00},
        {23,wait | 0x100}, {27,0xbf042122}, {28,0xbf85000d}, {37,0xd4000000},
        {40,wait | 0x100}}) {
        auto bad = code;
        bad[n] = value;
        reject(bad);
    }
    auto bad = code;
    bad.insert(bad.begin()+42,0x7e040230); // neither skipped payload defines s48
    reject(bad);
}

int main() {
    exercise(12,false);
    exercise(24,true);
}
