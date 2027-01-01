#pragma once
#include "archive_sample_view.hpp"
#include "archive_pixel.hpp"
#include "archive_pixel_coverage_test.hpp"

namespace archive_graphics {
// Generated allocations only. Check the requests emitted by the translator
// against the actual archive binder and an independent nearest-texel oracle.
inline int check_vector_bindings() {
    check_pixel_coverage();
    using namespace ps5::gpu;
    auto check = [](bool ok) {
        if (!ok) throw std::runtime_error("incorrect vector memory fixture");
    };
    auto reject = [&](std::string_view reason, auto operation) {
        try { operation(); }
        catch (const Error& error) { check(error.reason == reason); return; }
        throw std::runtime_error("accepted invalid vector memory binding");
    };
    auto translate = [](const std::vector<Word>& words) {
        ShaderRecompiler::RdnaProgram program;
        ShaderRecompiler::DecodeRdnaProgram(std::span(words),program);
        return pixel_msl(program,PixelRequest{});
    };

    auto invalid = [&](const auto& words, std::string_view reason = {}) {
        try { translate(words); }
        catch (const std::runtime_error& error) {
            check(std::string_view(error.what()).contains(reason));
            return;
        }
        check(false);
    };

    // Bias precedes paired U,V and still requires implicit derivatives.
    const std::vector<Word> biased{
        0xbefc030c,0xbe98047e,0xbefe0a7e,0x7e0a02f2,
        0xc8180000,0xc81c0100,0xc8190001,0xc81d0101,
        0xf0940108,0x00400205,0xbf8c3f70,0xbefe0418,
        0xf800180f,0x02020202,0xbf810000};
    const auto source = translate(biased).source;
    check(source.contains("in.attr0.x") && source.find("in.attr0.x") < source.find("in.attr0.y") &&
          source.find("in.attr0.y") < source.find("bias(as_type<float>(r12))") &&
          source.contains("bias(as_type<float>(r12))") && !source.contains("level("));
    auto bad = biased;
    bad.erase(bad.begin()+11);
    bad.erase(bad.begin()+1,bad.begin()+3);
    invalid(bad,"implicit derivatives");
    bad[6] = 0xf0900108; // explicit LOD consumes the third operand without WQM
    check(translate(bad).source.contains("level(as_type<float>("));
    bad = biased;
    bad[3] = 0x7e0802f2; // missing bias
    invalid(bad);
    bad = biased;
    bad[6] ^= 256; // mismatched P2
    invalid(bad);

    // XOR of the same defined mask removes no lanes. The terminal
    // filter re-expands the saved coverage before sampling.
    const std::vector<Word> filtered{
        0xbefc030c,0xbe98047e,0xbefe0a7e,0x7d840480,0x89ea6a6a,
        0x8a986a18,0xbf84000c,0xbefe0a18,
        0xc8180000,0xc81c0100,0xc8190001,0xc81d0101,
        0xf0800108,0x00400206,0xbf8c3f70,0xbefe0418,
        0xf800180f,0x02020202,0xbf810000,
        0xbefe0480,0xf8001c00,0,0xbf810000};
    const auto live = translate(filtered);
    check(live.samples.size() == 1 && live.source.contains("discard_fragment") &&
          live.source.find("image0.sample") < live.source.find("discard_fragment") &&
          !live.source.contains("level("));
    bad = filtered;
    bad[4] = 0x85ea807e; // reject all, even an invalid sampler is unreachable
    bad[13] = 0x00000206;
    const auto dead = translate(bad);
    check(dead.samples.empty() && !dead.source.contains(".sample(") && dead.source.contains("discard_fragment"));
    bad = filtered;
    bad[4] = 0x7d840680; // lane-dependent rejection cannot justify eager binding
    invalid(bad);
    bad = filtered;
    bad[14] |= 1; // sample still pending
    invalid(bad);
    bad = filtered;
    bad[7] = 0xbefe0418; // plain restore supplies no helpers
    invalid(bad);
    bad = filtered;
    bad[6] += 1;
    bad.insert(bad.begin()+12,0xbe880380); // clobbered sampler word
    invalid(bad,"sampler descriptor");

    // A partial wait makes only the first result available.
    auto two = filtered;
    two[6] += 4;
    two.insert(two.begin()+14,{0xf0800108,0x00400306,0xbf8c3f71,0x7e080302});
    check(translate(two).source.contains("texel56"));
    two[17] = 0x7e080303;
    invalid(two);

    // 28 reserved arguments leave room for exactly two data buffers and
    // one shape array. No partially emitted arguments on overflow.
    {
        MetalStage stage;
        for (unsigned i = 0; i < 27; ++i) stage.reads.push_back({i,0,4});
        stage.user_words = 2;
        stage.user_slot = 28;
        stage.buffers.resize(2);
        std::string args, body;
        VectorMemory::buffers(stage,args,body,check);
        check(stage.buffers[0].slot == 29 && stage.buffers[1].slot == 30 &&
              stage.buffers[0].shape_slot == 27 && stage.buffers[1].shape_slot == 27 &&
              args.contains("shapes [[buffer(27)]]") && body.contains("shape1 = shapes[1]"));
        auto exhausted = [&] {
            std::string a, b;
            try { VectorMemory::buffers(stage,a,b,check); }
            catch (const std::runtime_error&) { check(a.empty() && b.empty()); return; }
            check(false);
        };
        stage.user_slot = 16;
        exhausted();
        stage.user_slot = 28;
        stage.buffers.resize(3);
        exhausted();
        std::array<BufferView,2> views{{{0,16,25,{}},{0,8,35,{}}}};
        const auto first = indexed_shapes(views);
        check(first == std::vector<uint32_t>{4,25,2,35});
        views[0].stride = 12;
        views[1].records = 2;
        check(indexed_shapes(views) == std::vector<uint32_t>{3,25,2,2} && first[0] == 4);
    }

    // 4x4, RGBA8, 256-byte pitch. UV=(.5,.5), offset=(-1,+1).
    std::array<uint8_t,1024> pixels{};
    pixels[3*256+4+1] = 73;
    pixels[3*256+4+3] = 91;
    pixels[256+4+1] = 42;
    const Snapshot memory[]{{0x1000,pixels}};
    std::array<Word,12> user{0x10,0xc3800000,0x8000c000,0x90000fac,63,0,0,0,0x92,0,0,0};
    auto sample = translate({0x7e0802f0,0x7e0a02f0,0x7e1202ff,0x013f,0xf0dc0a0a,
                             0x00400009,0x0504,0xbf8c3f70,0xf800180f,0x01000100,0xbf810000});
    auto resolve = [&] {
        return resolve_sample(sample.samples.at(0),sample.reads,{},user,memory).image;
    };
    const auto view = resolve();
    check(view.width == 4 && view.height == 4 && view.row_bytes == 256);
    const auto pos = (view.height/2+1)*view.row_bytes + (view.width/2-1)*4;
    check(view.bytes[pos+1] == 73 && view.bytes[pos+3] == 91);
    check(sample.source.contains("uint4(as_type<uint>(texel16.y), as_type<uint>(texel16.w)"));
    user[8] = 0;
    reject("unsupported_sampler",resolve);
    const auto load = translate({0x7e080281,0x7e0a0281,0xf0000a08,4,0xbf8c3f70,
                                 0xf800180f,0x01000100,0xbf810000});
    const auto plain = resolve_sample(load.samples.at(0),load.reads,{},std::span(user).first(8),memory);
    check(plain.image.bytes[plain.image.row_bytes+5] == 42);

    // Two records with a leading word and trailing padding.
    const auto stage = translate({0x7e080281,0xe00c2004,0x80030004,0xbf8c3f70,
                                  0xf800180f,0x03020100,0xbf810000});
    const auto& request = stage.buffers.at(0);
    check(request.formatted_words == 4 && request.formatted_offset == 4 && request.extent == 20);
    const std::array<Word,12> data{0,1,2,3,4,0,0,11,12,13,14,0};
    const Snapshot records[]{{0x2000,{reinterpret_cast<const uint8_t*>(data.data()),sizeof(data)}}};
    std::array<Word,4> words{0x2000,24u<<16,2,0x4dfac};
    auto bind = [&] { return indexed_view(request,words,records); };
    const auto buffer = bind();
    check(buffer.records == 2 && buffer.stride == 24);
    for (unsigned n = 0; n < 4; ++n) {
        const auto last = (buffer.records-1)*buffer.stride + request.formatted_offset + 4*n;
        check(buffer.bytes[last] == 11+n);
        check(stage.source.contains("r0 < shape0.y ? data0[r0 * shape0.x + " +
                                    std::to_string(n+1) + "u] : 0u"));
    }
    // MTBUF format 77. VDATA aliases the index. Even XY needs all
    // sixteen bytes of the format to fit after the immediate offset.
    for (Word lanes : {2u,3u,4u}) {
        const Word op = 0xea682004u | ((lanes-1) << 16);
        auto read = [&](Word first, Word second, Word wait) {
            return translate({0x7e000281,0x7e020281,first,second,wait,
                              0xf800180f,(lanes-1)*0x01010101u,0xbf810000});
        };
        const auto wide = read(op,0x80030000,0xbf8c3f70);
        const auto& view = wide.buffers.at(0);
        check(view.formatted_words == lanes && view.formatted_offset == 4 &&
              view.extent == 4+4*lanes && wide.source.contains("const device uint* data0"));
        for (Word n = 0; n < lanes; ++n)
            check(wide.source.contains("r0 < shape0.y ? data0[r0 * shape0.x + " +
                                       std::to_string(n+1) + "u] : 0u"));
        check(!wide.source.contains("word8_" + std::to_string(lanes)));
        std::array<Word,4> desc{0x2000,24u<<16,2,0x4dfac};
        auto resolve = [&]{ return indexed_view(view,desc,records); };
        check(resolve().bytes[24+4*lanes] == 10+lanes);
        desc[1] = 16u<<16;
        reject("buffer_bounds",resolve);
        desc[1] = 24u<<16;
        desc[2] = UINT32_MAX;
        reject("buffer_bounds",resolve);
        desc[2] = 2;
        const Snapshot short_range[]{{0x2000,records[0].data.first(sizeof(data)-1)}};
        reject("missing_range",[&]{ (void)indexed_view(view,desc,short_range); });
        for (Word control : {0x14204u,0x4dfadu,0x4d204u}) {
            desc[3] = control;
            reject("unsupported_buffer_control",resolve);
        }
        auto invalid = [&](Word first, Word second = 0x80030000u, Word wait = 0xbf8c3f70u) {
            try { (void)read(first,second,wait); }
            catch (const std::runtime_error&) { return; }
            throw std::runtime_error("accepted unsafe typed load");
        };
        invalid(op,0x80030000,0xbf8c3f71); // last lane still pending
        invalid(op ^ 0x2000); // no index
        invalid(op | 2); // unaligned
        invalid(op ^ 0x80000); // different conversion
        invalid(op | 0x4000); // GLC
        invalid(op,0x81030000); // nonzero SOFFSET
        invalid(op,0x80830000); // TFE
        if (lanes == 2) invalid(0xea013008); // IDXEN + OFFEN, float2
        if (lanes == 3) invalid(0xea6a3000); // IDXEN + OFFEN, float4
    }

    // R32_FLOAT uses one exact word even if the descriptor supplies a
    // different default format. Read the last record and retain -0 bits.
    const auto typed = translate({0x7e080281,0xe8b02004,0x80030004,0xbf8c3f70,
                                  0xf800180f,0,0xbf810000});
    const auto& t = typed.buffers.at(0);
    check(t.typed == TypedFormat::float_x && t.extent == 8 && !t.formatted_words &&
          typed.source.contains("r0 < shape0.y ? data0[r0 * shape0.x + 1u] : 0u"));
    const std::array<Word,4> floats{0,0x3f800000,0,0x80000000};
    const Snapshot storage[]{{0x2800,{reinterpret_cast<const uint8_t*>(floats.data()),sizeof(floats)}}};
    std::array<Word,4> descriptor{0x2800,8u << 16,2,0x16204};
    auto resolve_typed = [&]{ return indexed_view(t,descriptor,storage); };
    const auto last = resolve_typed();
    check(last.records == 2 && last.stride == 8 && last.bytes[last.stride + 7] == 0x80);
    descriptor[3] = 0x14204;
    check(resolve_typed().bytes.data() == last.bytes.data());
    descriptor[3] = 0x16205;
    reject("unsupported_buffer_control",resolve_typed);
    descriptor[3] = 0x16204;
    descriptor[1] = 4u << 16;
    reject("buffer_bounds",resolve_typed);
    descriptor[1] = 8u << 16;
    descriptor[2] = UINT32_MAX;
    reject("buffer_bounds",resolve_typed);
    descriptor[2] = 2;
    reject("missing_range",[&]{ (void)indexed_view(t,descriptor,{}); });
    reject("unsupported_buffer_control",[&]{ (void)indexed_view(request,descriptor,storage); });
    words[1] = 16u<<16;
    reject("buffer_bounds",bind);
    words[1] = 24u<<16;
    words[2] = 3;
    reject("missing_range",bind);
    return 0;
}
}
