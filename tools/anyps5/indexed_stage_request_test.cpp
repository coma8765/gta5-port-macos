#include "indexed_stage_request.hpp"
#include "indexed_literal_sampler.hpp"
#include "../../experiments/live/scoped_indexed_context_wire.hpp"

#include <fstream>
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
    void stage(Word header, Word code, bool vertex, const Words& body) {
        const Word slot = vertex ? 0xc8 : 8;
        const Word resource = vertex ? 0x8a : 0xa;
        const Word offset = vertex ? 256 : 0;
        Words h(53);
        h[0] = 0x34333231;
        h[1] = 0x18;
        h[4] = code;
        h[8] = header+96;
        h[16] = h.size()*4;
        h[17] = offset+body.size()*4;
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
        program.insert(program.end(),body.begin(),body.end());
        add(code,program);
    }
    Fixture(const Words& vs = {0xbf800000,0xbf810000}, const Words& ps = {0xbf800000,0xbf810000}) {
        stage(0x2000,0x3000,true,vs);
        stage(0x4000,0x5000,false,ps);
        add(0x6000,{0x7000,16<<16,4,0x5204});
        // Skip vertex zero via INDEX_OFFSET, XY starts one float into each vertex.
        add(0x7000,{0,0,0,0, 0,0xbf800000,0xbf800000,0, 0,0x3f800000,0xbf800000,0,
                    0,0xbf800000,0x3f800000,0});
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

// Simulate the live packet layout offline. No frame submission or display.
std::vector<uint8_t> synthetic_pair(bool primitive = false) {
    // Explicit constant position (0,0,0,1). Export a constant packed
    // fragment color to each declared MRT. Only MRT0 has writes enabled.
    Words vs{0x7e120280,0x7e140280,0x7e040280,0x7e0602f2};
    if (primitive) {
        // Extract the primitive count, set EXEC, export one primitive,
        // then set EXEC from the vertex count before exporting position.
        vs.insert(vs.end(), {0x9384ff03,0x80008,0x818404c0,0x90fe04c1,
                             0xf8000941,0,0xbf800000,
                             0x8704ff03,255,0x818404c0,0x90fe04c1});
    }
    vs.insert(vs.end(), {0xf80008cf,0x03020a09,0xbf810000});
    Words ps{0x7e040280,0x7e0602f2,0x5e080503,0x5e0a0702};
    for (Word i = 0; i < 6; ++i) {
        const Word done = i == 5 ? 0x1800 : 0;
        ps.insert(ps.end(), {0xf800040f | (i << 4) | done,0x0504});
    }
    ps.push_back(0xbf810000);
    Fixture f(vs,ps);
    auto& capture = f.capture;
    capture.origin = ps5::gpu::Origin::live;
    auto& stream = capture.commands.words;
    if (primitive) {
        auto instances = std::ranges::find(stream, 0xc0002f00u);
        check(instances != stream.end() && instances+1 != stream.end());
        instances[1] = 1; // One triangle, three distinct vertices.
    }
    const Words draw(stream.end()-5,stream.end());
    stream.resize(stream.size()-draw.size());
    std::vector<size_t> offsets;
    for (int i = 0; i < 2; ++i) {
        offsets.push_back(stream.size());
        stream.insert(stream.end(),draw.begin(),draw.end());
        // Each independent pass ends in a complete graphics barrier.
        for (Word event : {0x407,0x410,0x2e,0x2c})
            stream.insert(stream.end(), {0xc0004600,event});
        const Word scratch = capture.commands.address + 4*(stream.size()+1);
        stream.insert(stream.end(), {
            0xc0081000,0,0,0,0,0,0,0,0,0,
            0xc0055000,0x40000000,0,0,scratch,0,4,
            0xc0064900,0x514,0x20000000,scratch,0,1,0,0,
            0xc0027904,0x342,0xc8010000,scratch,
            0xc0053c00,0x13,scratch,0,1,UINT32_MAX,0x19,
            0xc0017904,0x342,0xc8000000,
            0xc0065800,0x7fc0,0xfffffffe,0xff,1,0,0x19,0x103e0});
    }
    stream.insert(stream.end(), {0xc0064900,0x528,0x40000000,0xd000,0,31,0,0});
    const auto bytes = ps5::gpu::encode_submission(capture);
    const auto replay = ps5::gpu::decode_submission(bytes);
    const auto plan = ps5::runtime::live_profile::plan_scoped_indexed(replay);
    check(plan.draws == offsets && !plan.handle && plan.dispatches.empty());
    std::vector<IndexedPassBindings> passes;
    ps5::runtime::live_profile::scoped_indexed_draws(replay,0,0,0,0,0,nullptr,{},nullptr,&passes);
    check(passes.size() == offsets.size());
    for (size_t i = 0; i < passes.size(); ++i) {
        check(passes[i].draw == offsets[i]);
        indexed_request::with_requests(replay,passes[i],[&](const auto& vertex,const auto& pixel,const auto&) {
            check(std::ranges::equal(vertex.shader.code,vs) && std::ranges::equal(pixel.shader.code,ps));
        });
    }
    return bytes;
}

void reject(std::string_view reason, auto change) {
    Fixture f;
    auto pass = f.pass();
    change(f.capture.resources,pass);
    try {
        indexed_request::with_requests(f.capture,pass,[](const auto&,const auto&,const auto&) { check(false); });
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

int main(int argc, char** argv) try {
    {
        // GFX10 immediate MOVK, BFM, MOV literal, MOV zero, sample_lz and end.
        const Words program{0xb0040092,0x92058c8c,0xbe8603ff,0x05500000,0xbe870380,
                            0xf09c0f28,0x00220000,0xbf810000};
        auto proof=indexed_literals::prove(program);
        check(proof && *proof==ps5::gpu::IndexedSamplerSites{0,1,2,4,5});
        auto result=ps5::gpu::indexed_literal_sampler(program,*proof);
        check(result && result->image_slot==8 &&
              result->descriptor==std::array<Word,4>{0x92,0xfff000,0x05500000,0});
        for (Word prefix : {0xbf880001u,0xbe880380u}) {
            auto bad=program;
            bad.insert(bad.begin(),prefix); // branch into definitions or overwrite the image
            check(!indexed_literals::prove(bad));
        }
        auto bad=program;
        bad[4]=0xbe870318; // scalar source, not a literal
        check(!indexed_literals::prove(bad));
        bad=program;
        bad.insert(bad.end()-1,0xbf88fff9); // back edge
        check(!indexed_literals::prove(bad));
        bad=program;
        bad.insert(bad.begin()+5,0xbe840318); // clobber the first definition
        check(!indexed_literals::prove(bad));
    }
    const bool primitive = argc == 3 && std::string_view(argv[1]) == "--write-primitive";
    const auto bytes = synthetic_pair(primitive);
    if (argc==4 && std::string_view(argv[1])=="--write-window") {
        auto capture=ps5::gpu::decode_submission(bytes);
        std::vector<IndexedPassBindings> passes;
        ps5::runtime::live_profile::scoped_indexed_draws(capture,0,0,0,0,0,nullptr,{},nullptr,&passes);
        auto pass=passes.front();
        auto& words=capture.commands.words;
        capture.commands.address=0x10000;
        const Words draw(words.begin()+pass.draw,words.begin()+pass.draw+5);
        words.resize(pass.draw);
        for (size_t i=0;i<=256;++i) {
            pass.draw=words.size();
            words.insert(words.end(),draw.begin(),draw.end());
        }
        words.insert(words.end(),{0xc0021018,1,0,0});
        words.insert(words.end(),draw.begin(),draw.end());
        words.insert(words.end(),{0xc004105c,1,0,1,0,0});
        auto save=[](const char* path,const auto& data) {
            std::ofstream out(path,std::ios::binary);
            out.write(reinterpret_cast<const char*>(data.data()),data.size());
            out.close();
            check(bool(out));
        };
        save(argv[2],ps5::gpu::encode_submission(capture));
        save(argv[3],indexed_context_wire(256,pass,{}));
        return 0;
    }
    if (argc == 3 && (primitive || std::string_view(argv[1]) == "--write-synthetic")) {
        std::ofstream out(argv[2],std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()),bytes.size());
        out.close();
        if (!out) throw std::runtime_error("cannot write synthetic submission");
        return 0;
    }
    if (argc != 1) throw std::runtime_error("usage: indexed_stage_request_test [--write-synthetic|--write-primitive PATH]");
    Fixture f;
    auto pass = f.pass();
    unsigned visits = 0;
    auto verify = [&](const RecompileRequest& vs, const RecompileRequest& ps, const auto& range) {
        check(range.base == 1 && range.minimum == 1 && range.maximum == 3);
        ++visits;
        check(vs.shader.stage == ShaderStage::Vertex && ps.shader.stage == ShaderStage::Fragment);
        check(vs.context.waveSize == (visits == 1 ? 64 : 32));
        check(vs.target.subgroupSize == vs.context.waveSize && ps.target.subgroupSize == 32);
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
    pass.cx[0x2d5] |= 0x400000;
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
    {
        Fixture extended;
        auto current=extended.pass();
        auto& header=extended.capture.resources.at(2).bytes;
        auto put=[&](size_t at,auto value){ std::memcpy(header.data()+at,&value,sizeof(value)); };
        put(128+32,Word(0x4000+208));
        put(128+40,uint16_t{4});
        put(128+52,uint16_t{1});
        put(184+10,uint16_t{0});
        put(208,uint16_t{0x8020});
        current.sh[12]=0xd000;
        current.sh[13]=0;
        extended.add(0xd000,{0x7000,16<<16,4,0x5204});
        auto invoke=[&](bool retained=false) {
            indexed_request::with_requests(extended.capture,current,[&](const auto&,const auto& ps,auto) {
                check(ps.context.userData.size()==2 && ps.context.userData[0]==0xd000);
                const auto& table=ps.context.memory.back();
                check(table.guestAddress==0xd000 && table.bytes.size()==16);
            },retained);
        };
        auto expect=[&](std::string_view reason, bool retained=false) {
            try { invoke(retained); }
            catch(const Error& e) {check(e.reason==reason);return;}
            catch(const std::runtime_error& e) {check(e.what()==reason);return;}
            check(false);
        };
        invoke();
        expect("unsupported_indexed_stage_layout",true);
        current.sh[13]=0x10000;
        expect("invalid_indexed_extended_pointer");
        current.sh[13]=0;
        current.sh[12]+=2;
        expect("invalid_indexed_extended_pointer");
        current.sh[12]=0xd000;
        extended.capture.resources.back().bytes.resize(8);
        extended.add(0xd008,{4,0x5204});
        expect("missing_indexed_extended_table");
    }
    ordinary_draw();
    return 0;
} catch (const Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
