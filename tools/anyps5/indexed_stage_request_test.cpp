#include "indexed_stage_request.hpp"

#include <iostream>

namespace {
using indexed_request::IndexedPassBindings;
using Words = std::vector<Word>;

void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("indexed stage assertion at line " + std::to_string(line));
}

struct Fixture {
    SubmissionCapture capture{ps5::gpu::Origin::generated,1,1,0x100,{0x1000,{}},{},{},{}};
    void add(Word address, const Words& words) {
        auto& r = capture.resources.emplace_back();
        r.address = address;
        r.bytes.resize(words.size()*4);
        std::memcpy(r.bytes.data(),words.data(),r.bytes.size());
    }
    void stage(Word header, Word code, bool vertex) {
        const Word slot = vertex ? 0xc8 : 8;
        const Word resource = vertex ? 0x8a : 0xa;
        const Word offset = vertex ? 256 : 0;
        Words h(53);
        h[0] = 0x34333231;
        h[1] = 0x18;
        h[4] = code;
        h[8] = header+96;
        h[16] = h.size()*4;
        h[17] = offset+8;
        h[22] = (vertex ? 2u : 1u)<<16;
        h[23] = 4;
        h[24] = slot;
        h[25] = (code+offset)>>8;
        h[26] = slot+1;
        h[27] = 0x10000;
        h[28] = resource;
        h[29] = vertex ? 0x80012000 : 0x20034000;
        h[30] = resource+1;
        h[31] = vertex ? 8 : 4;
        h[2] = header+128;
        h[32] = header+184;
        h[43] = 11;
        std::fill(h.begin()+46,h.begin()+52,UINT32_MAX);
        if (vertex) {
            // Direct slots 8 and 10 point to user words 0 and 2.
            h[50] = 0xffff0000;
            h[51] = 2;
            h[12] = header+208;
            h[20] = 1;
            h[52] = 0x00020902; // semantic 2, VGPR 9, two elements
        }
        add(header,h);
        Words program(offset/4,0xdeadbeef);
        program.insert(program.end(), {0xbf800000,0xbf810000});
        add(code,program);
    }
    Fixture() {
        stage(0x2000,0x3000,true);
        stage(0x4000,0x5000,false);
        add(0x6000,{0x7000,16<<16,4,0x5204});
        add(0x7000,Words(16));
        add(0x8000,{0,0,(4<<14)|(64<<7)|(1<<5)});
        add(0x9000,{0x000000ff,0x00010002}); // skip first u16, then 0,2,1
        add(0xa000,{0x2d5,0x02002000,0x207,0,0x1b6,1,0x1b3,2,0x1b4,2,0x191,0,
                    0x203,0x10,0x1c5,0x454444,0x8f,0xffffff,0x8e,15,0x31c,0x8828});
        add(0xb000,{0xc8,0x31,0xc9,0x10000,0x8a,0x80012000,0x8b,8,
                    8,0x50,9,0x10000,0xa,0x20034000,0xb,4});
        add(0xc000,{0x242,4,0x24a,1});
        capture.commands.words = {
            0xc0039f00,0xa000,0,0x80000000,11,
            0xc0036300,0xb000,0,0x80000000,8,
            0xc0036400,0xc000,0,0x80000000,2,
            0xc0047600,0x8c,0x6000,0,0x8000,0,
            0xc0027600,0xc,33,44,
            0xc0002f00,2,0xc0012600,0x9000,0,0xc0001300,4,0xc0017a00,0x20000243,0x400,
            0xc0033500,3,1,3,0};
    }
    IndexedPassBindings pass() const {
        std::vector<IndexedPassBindings> passes;
        ps5::runtime::live_profile::scoped_indexed_draws(capture,0,0,0,0,0,nullptr,{},nullptr,&passes);
        check(passes.size() == 1);
        return passes.front();
    }
};

void reject(std::string_view reason, auto change) {
    Fixture f;
    auto pass = f.pass();
    change(f.capture.resources,pass);
    try {
        indexed_request::with_requests(f.capture,pass,[](const auto&,const auto&) { check(false); });
    } catch (const Error& e) {
        check(e.reason == reason);
        return;
    } catch (const std::runtime_error& e) {
        check(e.what() == reason);
        return;
    }
    check(false);
}

void ordinary_draw() {
    Fixture f;
    auto& cx = f.capture.resources[8];
    f.capture.resources[10].bytes[12] = 0; // automatic draw starts at vertex zero
    Word info = 0x8028;
    std::memcpy(cx.bytes.data()+cx.bytes.size()-4,&info,4);
    auto& commands = f.capture.commands.words;
    commands.resize(25);
    commands.insert(commands.end(),{0xc0012d00,6,2});
    std::vector<ps5::gpu::Snapshot> memory;
    for (const auto& r : f.capture.resources) memory.push_back({r.address,r.bytes});
    auto events = ps5::gpu::CommandReducer{}.reduce_ordered({commands,memory},f.capture.commands.address);
    const auto& draw = std::get<CommandEvent>(events.at(0));
    validate_vertex_route(draw);
    check(user_words(draw,12,require_user_count(draw,11)) == Words{33,44});
    check(decode_pixel_context(draw,0).targetOutputMode[5] == 4);
    check(export_mappings(draw)[0] == 0xe4 && !Target().fragmentBarycentricBuiltins);
    info = 0x8828;
    std::memcpy(cx.bytes.data()+cx.bytes.size()-4,&info,4);
    events = ps5::gpu::CommandReducer{}.reduce_ordered({commands,memory},f.capture.commands.address);
    try {
        (void)export_mappings(std::get<CommandEvent>(events.at(0)));
        check(false);
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "unsupported_color_export_mapping");
    }
}
}

int main() try {
    Fixture f;
    auto pass = f.pass();
    unsigned visits = 0;
    auto verify = [&](const RecompileRequest& vs, const RecompileRequest& ps) {
        ++visits;
        check(vs.shader.stage == ShaderStage::Vertex && ps.shader.stage == ShaderStage::Fragment);
        check(vs.shader.codeAddress == 0x3100 && vs.shader.code.size() == 2 && vs.shader.code[0] == 0xbf800000);
        check(vs.graphics->linkedPrograms.data() == ps.graphics->linkedPrograms.data());
        check(vs.graphics->linkedPrograms.size() == 2 && vs.graphics->firstUserSgpr == 8);
        check(ps.graphics->firstUserSgpr == 0 && ps.context.userData[1] == 44);
        const auto& draw = vs.graphics->draw;
        check(draw.indexAddress == 0x9002 && draw.indexCount == 3 &&
              draw.indexElementBytes == 2 && draw.instanceCount == 2);
        check(vs.context.floatMode->floatMode == 0x12 && vs.context.floatMode->fp16Overflow);
        check(ps.context.floatMode->floatMode == 0x34 && ps.context.floatMode->fp16Overflow);
        check(vs.context.vertex->resourcesNum == 1 && vs.context.vertex->resources[0].fields[0] == 0x7004);
        check(vs.context.vertex->resourcesDst[0].registerStart == 9);
        check(ps.context.pixel->targetOutputMode == std::array<uint8_t,8>{4,4,4,4,5,4,0,0});
        check(ps.context.pixel->targetExportMapping[0] == 0xe4 && ps.target.fragmentBarycentricBuiltins);
    };
    indexed_request::with_requests(f.capture,pass,verify);
    pass.cx[0x31c] = 0x10008024;
    indexed_request::with_requests(f.capture,pass,verify);
    check(visits == 2);
    reject("unsupported_vertex_routing", [](auto&,auto& p){ p.cx[0x2d5] |= 0x20; });
    reject("missing_stage_user_word", [](auto&,auto& p){ p.sh.erase(13); });
    reject("stage_user_count_overflow", [](auto&,auto& p){ p.sh[0x8b] |= 1u<<27; });
    reject("mismatched_indexed_stage_resources", [](auto&,auto& p){ p.sh[0x8a] ^= 1; });
    reject("unsupported_scoped_indexed_draw", [](auto&,auto& p){ p.sh[9] = 0; });
    reject("missing_indexed_vertex_header", [](auto&,auto& p){ p.sh[0xc8]++; });
    reject("missing_indexed_vertex_header", [](auto& r,auto&){ r[0].bytes[90] = 1; });
    reject("unsupported_scoped_indexed_draw", [](auto& r,auto&){ r[0].bytes[32] = 104; });
    reject("unsupported_indexed_stage_layout", [](auto& r,auto&){ r[0].bytes[204] = 0; }); // overlapping table pointers
    reject("invalid_indexed_semantic", [](auto& r,auto&){ r[0].bytes[210] = 0; }); // empty semantic
    reject("missing_range", [](auto& r,auto&){ r[0].bytes[208] = 3; });
    reject("missing_range", [](auto& r,auto&){ r[5].bytes.resize(32); });
    reject("missing_pixel_context_register_0x32b", [](auto&,auto& p){ p.cx[0x8e] |= 0xf0; });
    reject("unsupported_color_export_mapping", [](auto&,auto& p){ p.cx[0x31c] = 0; });
    reject("short_indexed_sampler_bank", [](auto& resources, auto&) {
        auto& h = resources[2].bytes;
        const Word table = 0x4000+208;
        std::memcpy(h.data()+128+24,&table,4);
        h[128+50] = 1;
        h[209] = 0x80;
    });
    ordinary_draw();
    return 0;
} catch (const Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
