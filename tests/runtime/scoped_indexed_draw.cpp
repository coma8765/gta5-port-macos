#include "../../experiments/live/scoped_indexed_context_wire.hpp"
#include "scoped_indexed_compiler_window.hpp"
#include "scoped_indexed.hpp"
#include "scoped_indexed_bindings.hpp"
#include "scoped_resources.hpp"
#include "scoped_indexed_plan.hpp"
#include "scoped_write_set.hpp"
#include "indexed_fragment_cases.hpp"

#include <cstdlib>
#include <iostream>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>

using namespace ps5;
using namespace ps5::runtime::live_profile;

void check_array_texture();
void check_mixed_retained(const MixedIndexedRun&,const std::function<void(IndexedCompilerTools)>&);

namespace {
using Word = uint32_t;
using Words = std::vector<Word>;
constexpr Word width = 1152, height = 640, handle = 7, slot = 0;
constexpr Word target = 0x10000000, mask = 0x18000000;
constexpr Word cx = 0x10000, sh = 0x11000, uc = 0x12000;
constexpr Word vs_header = 0x13000, ps_header = 0x14000, vs_code = 0x15000, ps_code = 0x16000;
constexpr Word indices = 0x17000, vertices = 0x18000, matrix = 0x19000, controls = 0x1a000;
constexpr Word table = 0x1b000, metadata = 0x1c000, texture = 0x1d000, predicate = 0x1e000;
constexpr Word mip_texture = 0x40000, mask_controls = 0x22000, coverage = 0x23000;

void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("indexed draw assertion at line " + std::to_string(line));
}

struct Fixture {
    gpu::SubmissionCapture capture{gpu::Origin::generated, 1, 1, 0x100, {0x1000, {}}, {}, {}, {}};
    size_t first{}, second{}, pixel{}, flip{};

    void add(Word address, const Words& words) {
        auto& r = capture.resources.emplace_back();
        r.address = address;
        r.bytes.resize(4 * words.size());
        std::memcpy(r.bytes.data(), words.data(), r.bytes.size());
    }
    void emit(std::initializer_list<Word> packet) {
        auto& w = capture.commands.words;
        w.insert(w.end(), packet);
    }
    void bank(Word opcode, Word address, const Words& pairs) {
        add(address, pairs);
        emit({opcode, address, 0, 0x80000000, Word(pairs.size()/2)});
    }
    // Synthetic relocated headers. The code is deliberately opaque. The
    // primitive entry starts one 256-byte block into its allocation.
    void shader(Word address, Word code, Word type, Word reg, Word offset) {
        Words header(28);
        header[0] = 0x34333231;
        header[1] = 0x18;
        header[4] = code;
        header[8] = address + 96;
        header[16] = 112;
        header[17] = offset + 16;
        header[22] = type << 16;
        header[23] = 2;
        header[24] = reg;
        header[25] = (code + offset) >> 8;
        header[26] = reg+1;
        add(address, header);
        Words program(offset/4 + 4);
        program[offset/4] = type;
        add(code, program);
    }
    Fixture() {
        shader(vs_header, vs_code, 2, 0xc8, 256);
        shader(ps_header, ps_code, 1, 8, 0);
        add(indices, {99, 2,4,3, 3,4,5, 5,4,3});
        add(vertices + 80, Words(40, 0x55555555));
        add(matrix, Words(16, 0x01010101));
        add(controls, Words(4, 0x02020202));
        add(table + 16, {vertices, 40u << 16, 6, 0x5204});
        add(metadata, {0x26e1, 0x42021, 0x62021, 0x81c61});
        add(texture, Words(64, 0x04030201));
        add(predicate, {0,0});
        emit({0xc0021018, handle, slot, 0});
        constexpr Word extent = (height << 16) | width;
        auto bits = [](float x) { return std::bit_cast<Word>(x); };
        bank(0xc0039f00, cx, {
            0x318,target>>8, 0x390,0, 0x31b,0, 0x31c,0xa828, 0x31d,0, 0x31e,0x48,
            0x31f,mask>>8, 0x398,0, 0x321,target>>8, 0x3a0,0, 0x323,0, 0x324,0, 0x325,0,
            0x3b8,0x4dc6c000, 0x3b0,((width-1)<<14)|(height-1),
            0x1e0,0x65010504, 0x8e,15, 0x8f,15, 0x1c5,4,
            0x200,0, 0x201,0, 0x203,0x10, 0x204,0x1080000, 0x205,0x240, 0x292,2,
            0x191,0, 0x192,3, 0x1b6,2, 0x1b3,2, 0x1b4,2, 0x1b8,0x1000000,
            0xc,0, 0xd,extent, 0x94,0, 0x95,extent,
            0x10f,bits(width*0.5f), 0x110,bits(width*0.5f),
            0x111,bits(height*-0.5f), 0x112,bits(height*0.5f), 0x113,bits(1.f), 0x114,0});
        bank(0xc0036300, sh, {0xc8,(vs_code+256)>>8, 0xc9,0, 8,ps_code>>8, 9,0, 0x8b,0x30010, 0xb,0x20});
        bank(0xc0036400, uc, {0x242,4, 0x24a,0});
        emit({0xc0087600,0x8c, matrix,16<<16,4,0x4dfac, table,0,metadata,0});
        pixel = capture.commands.words.size();
        emit({0xc0107600,12, texture>>8,0x03800000,0,0x90100fac,0,0x700000,0,0,
              0x92,0xfff000,0x6500000,0, controls,16<<16,1,0x4dfac});
        emit({0xc0002f00,1, 0xc0012600,indices,0, 0xc0001300,10, 0xc0017a00,0x20000243,0x401});
        first = capture.commands.words.size();
        emit({0xc0033500,6,1,6,0});
        second = capture.commands.words.size();
        emit({0xc0033500,3,7,3,0});
        emit({0xc0022000,0x31100,predicate,0, 0xc0023f01,0x20000,0,0x0f200001, 0xc0022000,0x1100,0,0});
        flip = capture.commands.words.size();
        emit({0xc004105c,handle,slot,1,0,0});
    }

    std::vector<uint8_t>& bytes(Word address) {
        auto it = std::ranges::find(capture.resources, address, &gpu::Resource::address);
        check(it != capture.resources.end());
        return it->bytes;
    }
    void put(Word address, size_t index, Word value) {
        auto& b = bytes(address);
        check((index+1)*4 <= b.size());
        std::memcpy(b.data()+index*4, &value, 4);
    }
    void change(Word address, Word reg, Word value) {
        auto& b = bytes(address);
        for (size_t i = 0; i < b.size(); i += 8) {
            Word key;
            std::memcpy(&key, b.data()+i, 4);
            if (key == reg) return put(address, i/4+1, value);
        }
        throw std::runtime_error("missing test register");
    }
    auto bind() const { return scoped_indexed_draws(capture, handle, slot, target, width, height); }
    void scissors(Word offset, Word tl, Word br, Word reg, bool restore = true) {
        add(0x20000, {0x80, offset, reg, tl, reg+1, br});
        auto& w = capture.commands.words;
        if (restore) {
            add(0x21000, {0x80, 0, reg, 0x80000000, reg+1, 0x40004000});
            w.insert(w.begin()+second+5, {0xc0039f00, 0x21000, 0, 0x80000000, 3});
        }
        w.insert(w.begin()+second, {0xc0039f00, 0x20000, 0, 0x80000000, 3});
    }
};

Words install_programs(Fixture& f) {
    // llvm-mc -triple=amdgcn -mcpu=gfx1030, tests/gpu/indexed_vertex.s
    // with table entry 1, and tests/gpu/interpolation.s with M0 in S16.
    const Words vertex{
        0x93ebff03, 0x80008, 0x8f6a8c6b, 0x8700ff03, 0xff, 0x887c6a00,
        0xbf900009, 0x81ea6bc0, 0x90fe6ac1, 0xf8000941, 0, 0x81ea00c0, 0xbf8cff0f, 0x90fe6ac1,
        0xf4080406, 0xfa000010, 0xbf8cc07f, 0xe0342018, 0x80040605, 0xe0382000, 0x80040805,
        0x7e040280, 0x7e0602f2, 0xbf8c3f70, 0xf80008cf, 0x03020706, 0xf800023f, 0x0b0a0908,
        0xf800020f, 0x03030303, 0xbf810000};
    const Words pixel{
        0xbfa00001, 0xbefc0310, 0xbeea047e, 0xbefe0a7e,
        0xc8200400, 0xc8240500, 0xc8300200, 0xc8280000, 0xc8250501, 0xc8210401,
        0xf0800f08, 0x00400408, 0xc82c0100, 0xc8000300, 0xc8290001, 0xc8310201,
        0xc82d0101, 0xc8010301, 0xbf8c3f70, 0x1008090a, 0x100a1705, 0x100c1906,
        0x100e0f00, 0x5e120f06, 0x5e100b04, 0xbefe046a, 0xf8001c0f, 0x00000908, 0xbf810000};
    auto install = [&](Word header, Word code, size_t offset, const Words& words) {
        auto& b = f.bytes(code);
        b.resize(offset + words.size()*4);
        std::memcpy(b.data()+offset, words.data(), words.size()*4);
        f.put(header, 17, b.size());
    };
    install(vs_header, vs_code, 256, vertex);
    install(ps_header, ps_code, 0, pixel);
    return vertex;
}

void prepared_draws() {
    Fixture f;
    const auto vertex = install_programs(f);
    auto draws = f.bind();
    unsigned resolutions = 0;
    auto resolve = [&](Word reg, Word low, Word high) {
        ++resolutions;
        const auto& stage = reg == 0xc8 ? draws.front().vertex : draws.front().fragment;
        check(!high && stage.entry == (low << 8));
        return stage;
    };
    IndexedShaderLibrary cache;
    for (const auto& d : draws) {
        const auto input = cache.prepare(d, resolve);
        check(input.clip_space && input.variant == gpu::IndexedVariant::interpolated);
        check(input.vertices.data() == d.vertices.data());
    }
    check(resolutions == 2);
    auto invalid = draws.back();
    invalid.texture = {};
    try {
        (void)cache.prepare(invalid, resolve);
        check(false);
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "invalid_indexed_texture_binding");
    }
    check(resolutions == 2);
    invalid.texture = draws.back().texture;
    invalid.stream_id = 0;
    try {
        (void)cache.prepare(invalid, resolve);
        check(false);
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "mismatched_indexed_vertex_stream");
    }
    // Identical instructions under a different HI flag must pass registration
    // verification again before the stage cache can supply a translation.
    for (bool primitive : {true, false}) {
        auto changed = f;
        const Word flag = 1u << 16;
        changed.change(sh, primitive ? 0xc9 : 9, flag);
        try {
            (void)changed.bind(); // old header no longer agrees with SH
            check(false);
        } catch (const std::runtime_error& e) {
            check(std::string_view(e.what()) == "unsupported_scoped_indexed_draw");
        }
        changed.put(primitive ? vs_header : ps_header, 27, flag);
        const auto rebound = changed.bind();
        unsigned verified = 0;
        auto verify = [&](Word slot, Word low, Word high) {
            ++verified;
            const auto& stage = slot == 0xc8 ? rebound.front().vertex : rebound.front().fragment;
            check(high == ((slot == 0xc8) == primitive ? flag : 0));
            check(stage.entry == (low << 8));
            return stage;
        };
        for (const auto& d : rebound)
            check(cache.prepare(d, verify).variant == gpu::IndexedVariant::interpolated);
        check(verified == 2);
        auto bad_binding = rebound.back();
        bad_binding.fragment_uniform = {};
        try {
            (void)cache.prepare(bad_binding, verify);
            check(false);
        } catch (const std::runtime_error& e) {
            check(std::string_view(e.what()) == "invalid_indexed_controls_binding");
        }
        check(verified == 2);
    }
    auto reordered = vertex;
    std::swap_ranges(reordered.begin()+17, reordered.begin()+19, reordered.begin()+19);
    reordered[23] = 0xbf8c0000;
    check(gpu::decode_indexed_vertex(reordered) == 1);
    auto bad = [&](Word address, size_t pc, std::string_view stage, std::string_view reason) {
        auto broken = f;
        broken.put(address, pc + (address == vs_code ? 64 : 0), 0xffffffff);
        const auto code = broken.bind();
        IndexedShaderLibrary cold;
        unsigned attempts = 0;
        for (int retry = 0; retry < 2; ++retry) {
            try {
                (void)cold.prepare(code.front(), [&](Word slot, Word, Word) {
                    ++attempts;
                    return slot == 0xc8 ? code.front().vertex : code.front().fragment;
                });
                check(false);
            } catch (const gpu::Error& e) {
                check(e.stage && e.stage == stage && e.offset == pc && e.reason == reason);
            }
        }
        check(attempts == 4);
    };
    bad(vs_code, 17, "vertex", "unsupported_indexed_vertex_fetch");
    bad(ps_code, 19, "fragment", "unsupported_interpolation_math");
}

void reject(auto mutate, std::string_view expected = "unsupported_scoped_indexed_draw",
            int line = __builtin_LINE()) {
    Fixture f;
    mutate(f);
    const auto before = f.capture;
    try { (void)f.bind(); }
    catch (const gpu::Error& e) { return check(e.reason == expected && before == f.capture, line); }
    catch (const std::runtime_error& e) { return check(e.what() == expected && before == f.capture, line); }
    throw std::runtime_error("invalid draw accepted at line " + std::to_string(line));
}

void indexed_intervals() {
    auto pack = [](Fixture& f, Word type, size_t width) {
        auto& w = f.capture.commands.words;
        w[f.first-1] = type;
        w[f.first-9] = 2;
        auto& bytes = f.bytes(indices);
        bytes.clear();
        for (Word v : {99,0,2,1,1,2,3,3,2,1}) {
            const auto raw = std::bit_cast<std::array<uint8_t,4>>(v);
            bytes.insert(bytes.end(), raw.begin(), raw.begin()+width);
        }
        f.change(uc,0x242,7);
        w.insert(w.begin()+f.first, {0xc0017a00,0x10000242,4, 0xc0017900,0x24a,2});
    };
    for (auto [type,width] : {std::pair{0x400u,2u}, {0x401u,4u}, {0x402u,1u}}) {
        Fixture f;
        pack(f,type,width);
        const auto bound = f.bind();
        check(bound.front().indices == Words{0,2,1,1,2,3,0,2,1,1,2,3});
        check(bound.back().indices == Words{2,1,0,2,1,0});
        check(bound.front().vertices.data() == f.bytes(vertices+80).data());
        reject([&](Fixture& x) {
            pack(x,type,width);
            x.bytes(indices).pop_back();
        }, "missing_range");
    }
    reject([](Fixture& x) { x.change(uc,0x242,7); });
    reject([](Fixture& x) { x.change(uc,0x24a,UINT32_MAX); });
    reject([](Fixture& x) { x.capture.commands.words[x.first-9] = gpu::generic_vertex_budget / 6 + 1; });
    reject([](Fixture& x) {
        auto& w = x.capture.commands.words;
        w[x.first+1] = w[x.first+3] = 5;
    });

    Fixture split;
    auto& w = split.capture.commands.words;
    w[split.pixel] = 0xc00c7600;
    w.insert(w.begin()+split.pixel+14, {0xc0047600,24});
    w.insert(w.begin()+split.pixel+20, {0xc0017600,43,77});
    split.change(sh,0xb,0x22);
    check(split.bind().front().fragment_uniform.data() == split.bytes(controls).data());
    reject([](Fixture& x) {
        auto& w = x.capture.commands.words;
        w[x.pixel] = 0xc00f7600;
        w.erase(w.begin()+x.pixel+17);
    });
    reject([](Fixture& x) {
        auto& w = x.capture.commands.words;
        w.insert(w.begin()+x.first, {0xc0027600,43,77,88});
    }, "unsupported_scoped_indexed_packet");
}

// The dedicated feedback planner separates the producer from plan.draws.
// The compiler wire still counts it before both display draws.
void feedback_context() {
    Fixture f;
    auto& w = f.capture.commands.words;
    const auto display = std::exchange(w, Words{});
    f.bank(0xc0039f00,0x20000,{0x318,0x400,0x8e,3});
    f.bank(0xc0036300,0x21000,{0xc8,0x300,0xc9,0,8,0x310,9,0,12,0x420});
    f.bank(0xc0036400,0x22000,{0x242,4,0x24a,11});
    f.emit({0xc0002f00,2,0xc0012600,indices,0,0xc0001300,10,0xc0017a00,0x20000243,0x400});
    OffscreenBindings feedback{.draw=w.size()};
    f.emit({0xc0033500,3,1,3,0});
    feedback.dispatch = w.size();
    f.emit({0xc0031500,16,16,1,0x41});
    const auto wait = w.size();
    w.insert(w.end(),display.begin(),display.end());
    const auto draws = scoped_indexed_draws(f.capture,handle,slot,target,width,height,nullptr,{},&feedback);
    check(draws.size()==2 && draws.front().offset==wait+f.first);
    const IndexedPassBindings producer{feedback.draw,feedback.index,feedback.cx,feedback.sh,feedback.uc};
    auto roundtrip = [&](size_t ordinal,const IndexedPassBindings& pass) {
        return decode_indexed_context(f.capture,ordinal,indexed_context_wire(ordinal,pass,{}));
    };
    const auto decoded = roundtrip(0,producer);
    check(decoded.index.address==indices+2 && decoded.index.bytes==6 && decoded.index.instances==2 &&
          decoded.uc.at(0x24a)==11 && decoded.cx.at(0x318)==0x400 && decoded.cx.at(0x8e)==3 &&
          decoded.sh.at(0xc8)==0x300 && decoded.sh.at(8)==0x310 && decoded.sh.at(12)==0x420);
    // Reduce the same display register writes as independent passes to
    // recover the original banks before the embedded path rebases indices.
    auto inputs = f.capture;
    inputs.commands.words.assign(display.begin()+4,display.begin()+f.second+5);
    std::vector<IndexedPassBindings> passes;
    scoped_indexed_draws(inputs,0,0,0,0,0,nullptr,{},nullptr,&passes);
    check(passes.size()==draws.size());
    for (auto& pass : passes) pass.draw += wait+4;
    const auto& consumer = passes.front();
    const auto first = roundtrip(1,consumer);
    const auto second = roundtrip(2,passes.back());
    check(first.index.address==indices+4 && first.index.bytes==24 && first.index.instances==1 &&
          first.cx.at(0x318)==target>>8 && first.uc.at(0x24a)==0 && first.sh.at(12)==texture>>8 &&
          first.sh.at(0xc8)==draws.front().vertex.entry>>8 && first.sh.at(8)==draws.front().fragment.entry>>8);
    check(second.draw==draws.back().offset && second.index.address==indices+28 && second.index.bytes==12);
    try { (void)roundtrip(0,consumer); check(false); }
    catch (const std::runtime_error& e) { check(std::string_view(e.what())=="invalid_indexed_context"); }
}

void feedback_interval() {
    auto bind = [](Word type, Word count, Word instances) {
        Fixture f;
        auto& w = f.capture.commands.words;
        w.resize(f.second);
        w[f.first-1] = type;
        w[f.first-9] = instances;
        w[f.first+1] = w[f.first+3] = count;
        w.erase(w.begin(),w.begin()+4);
        OffscreenBindings pass{.draw=f.first-4, .dispatch=w.size()};
        w.insert(w.end(), {0xc0031500,16,16,1,0x41});
        check(scoped_indexed_draws(f.capture,0,0,0,0,0,nullptr,{},&pass).empty());
        return pass.index;
    };
    const auto quad = bind(0x400,6,1);
    check(quad.address == indices+2 && quad.bytes == 12 && quad.first == 1);
    const auto triangle = bind(0x401,3,2);
    check(triangle.address == indices+4 && triangle.bytes == 12 &&
          triangle.count == 3 && triangle.instances == 2);
}

struct Mask {
    Word dimensions, layout, levels, records;
    size_t bytes;
};

// Change only the second draw to the mask profile. Return the start of
// its 20 pixel user words so mutations address the descriptor fields.
size_t bind_mask_inputs(Fixture& f, Mask kind) {
    f.add(0x20000, {0x1e0, 0x61070504});
    f.add(0x21000, {0xb, 0x28});
    f.add(mask_controls, Words(8, 0x12345678));
    f.add(coverage, Words(4 * kind.records, 0x87654321));
    f.add(mip_texture, Words(kind.bytes / 4, 0x01234567));
    auto& w = f.capture.commands.words;
    w.insert(w.begin() + f.second, {
        0xc0039f00, 0x20000, 0, 0x80000000, 1,
        0xc0036300, 0x21000, 0, 0x80000000, 1,
        0xc0147600, 12,
        mip_texture >> 8, 0xc8200000, kind.dimensions, kind.layout, 0, kind.levels, 0, 0,
        0x600, 0xfff000, 0x6f00000, 0,
        mask_controls, 16 << 16, 2, 0x4dfac,
        coverage, 16 << 16, kind.records, 0x4dfac});
    return f.second + 12;
}

void test_mask_draw(Mask kind) {
    Fixture f;
    const auto user = bind_mask_inputs(f, kind);
    const auto before = f.capture;
    const auto draws = f.bind();
    check(f.capture == before && draws.size() == 2);
    check(draws[0].coverage.empty() && draws[0].texture.size() == 4);
    const auto& d = draws[1];
    check(d.offset == user + 20 && d.indices == Words{2,1,0});
    check(d.texture.data() == f.bytes(mip_texture).data() && d.texture.size() == kind.bytes);
    check(std::ranges::equal(d.fragment_uniform, f.bytes(mask_controls)));
    check(std::ranges::equal(d.coverage, f.bytes(coverage)));
    auto producer = [](Word columns, Word high = 0) {
        OffscreenBindings pass{};
        pass.sh = {{12,mip_texture >> 8}, {13,0xc1d00000 | high}, {14,0x1fc000 | (32*columns-1)},
                   {15,0x91b0022c}, {16,0}, {17,0x700000}, {18,0}, {19,0}};
        return pass;
    };
    // Bind the physical producer range independently of the mip view.
    // A two-tile producer can also cover the entire smallest chain.
    for (Word columns : {1u,2u}) {
        auto staged = before;
        auto pass = producer(columns);
        const auto prefix = columns * 65536;
        auto& resource = staged.resources.back();
        check(resource.address == mip_texture);
        if (prefix == kind.bytes) staged.resources.pop_back();
        else {
            resource.address += prefix;
            resource.bytes.resize(kind.bytes-prefix);
        }
        const auto bound = scoped_indexed_draws(staged, handle, slot, target, width, height,
                                                 nullptr, {}, &pass);
        const auto texture = bound.back().texture;
        check(pass.sampled.size() == kind.bytes && texture.data() == pass.sampled.data());
        std::fill_n(pass.sampled.begin(), prefix, 0xab);
        check(texture[prefix-1] == 0xab &&
              std::ranges::equal(texture.subspan(prefix), d.texture.subspan(prefix)));
    }
    // A missing suffix cannot be inferred from the producer. Failure
    // must leave no partially populated buffer that another draw can bind.
    {
        auto staged = before;
        staged.resources.pop_back();
        auto pass = producer(1);
        try {
            (void)scoped_indexed_draws(staged, handle, slot, target, width, height, nullptr, {}, &pass);
            check(false);
        } catch (const gpu::Error& e) {
            check(std::string_view(e.reason) == "missing_range" && pass.sampled.empty());
        }
    }
    // A different high address byte selects a separate allocation even
    // when the low address word is identical.
    {
        auto pass = producer(1,1);
        const auto bound = scoped_indexed_draws(f.capture, handle, slot, target, width, height,
                                                 nullptr, {}, &pass);
        check(pass.sampled.empty() && bound.back().texture.data() == d.texture.data());
    }
    // A valid descriptor for the other shape must not select this uniform.
    reject([&](Fixture& x) {
        const auto at = bind_mask_inputs(x, kind);
        x.capture.commands.words[at + 18] = kind.records == 6 ? 4 : 6;
    });
    // Format, tile mode, last mip, address mode, LOD, filter, border and both V# counts.
    for (auto [field, bit] : std::array<std::pair<unsigned, unsigned>,9>{{
             {1,20}, {3,20}, {5,4}, {8,0}, {9,12}, {10,20}, {11,0}, {14,0}, {18,0}}}) {
        reject([&](Fixture& x) {
            const auto at = bind_mask_inputs(x, kind);
            x.capture.commands.words[at + field] ^= 1u << bit;
        });
    }
    for (auto address : {mip_texture, mask_controls, coverage})
        reject([&](Fixture& x) {
            bind_mask_inputs(x, kind);
            x.bytes(address).pop_back();
        }, "missing_range");
}

#include "scoped_mixed_live_test.hpp"
#include "scoped_display_test.hpp"

void mixed_bindings(bool compiler = false, bool retained = false, bool segmented = false) {
    Fixture f;
    install_programs(f);
    auto backend = cpu::unicorn();
    auto& engine = *backend;
    services::ScopedMap mappings;
    services::ScopedVm vm;
    services::ScopedShader registry;
    constexpr Word output = 0x40000, commands = 0x28000, lists = 0x8000, label = 0x38000;
    const Word count = retained ? 2 : 482;
    engine.map(output,services::ScopedVm::page,6);
    engine.write(output,std::bit_cast<std::array<uint8_t,8>>(uint64_t(lists)));
    auto all = [](auto...){return true;};
    check(!mappings.map(engine,{.rdi=output,.rsi=output-lists,.rdx=0x32,.rcx=0x10},all,all));
    // Put the display headers, index data and restore table after the
    // diagnostic cutoff. Register the original relative shader metadata.
    for (auto address : {vs_header,ps_header}) {
        f.put(address,4,0);
        f.put(address,8,96-32);
        f.put(address,25,address == vs_header ? 1 : 0);
    }
    for (const auto& r : f.capture.resources) engine.write(r.address,r.bytes);
    check(!registry.create(engine.memory(),output,vs_header,vs_code,all));
    check(!registry.create(engine.memory(),output,ps_header,ps_code,all));

    auto& root = f.capture;
    root.resources.clear();
    root.origin = gpu::Origin::live;
    root.commands.address = commands;
    auto& w = root.commands.words;
    const auto suffix = std::exchange(w,Words{});
    constexpr Word narrow = 0x30000;
    engine.write(narrow,std::array<uint8_t,16>{});
    if (retained) {
        auto write = [&](Word address, auto data) {
            engine.write(address,std::bit_cast<std::array<uint8_t,sizeof(data)>>(data));
        };
        write(output,uint64_t(0x50000));
        check(!mappings.map(engine,{.rdi=output,.rsi=65536,.rdx=0x32,.rcx=0x10,.r8=0x100000},all,all));
        auto owned = [&](uint64_t a,size_t n,bool) { return mappings.owns_virtual(a,n); };
        w = generated_tiled_store(engine,registry,output,0x31000,0x32000,0x33000,0x34000,
                                  0x50000,owned,write);
    }
    // Topology, base vertex and index base are set only before the wait.
    engine.write(uc+12,std::bit_cast<std::array<uint8_t,4>>(retained ? 0u : 7u));
    engine.write(0xa000,std::bit_cast<std::array<uint8_t,8>>(std::array{0x24au,0u}));
    f.emit({0xc0036400,uc,0,0x80000000,2, 0xc0012600,indices,0, 0xc0001300,10});
    constexpr Word vertex_header = 0x20000, pixel_header = 0x21000;
    constexpr Word vertex_code = 0x22000, pixel_code = 0x23000, buffers = 0x24000, stream = 0x25000;
    if (compiler) {
        // Separate registered prefix programs. The vertex header declares
        // one direct constant buffer and one dynamic semantic at slot 0.
        for (bool vertex : {true,false}) {
            const auto header = vertex ? vertex_header : pixel_header;
            const auto code = vertex ? vertex_code : pixel_code;
            const Word slot = vertex ? 0xc8 : 8;
            std::array<Word,56> h{};
            h[0] = 0x34333231;
            h[1] = 0x18;
            h[2] = 112-8;
            h[8] = 96-32;
            h[16] = sizeof(h);
            h[17] = 16;
            h[22] = (vertex ? 2u : 1u)<<16;
            h[23] = 2;
            h[24] = slot;
            h[26] = slot+1;
            h[28] = 168-112;
            h[39] = 11;
            std::fill_n(h.begin()+42,6,UINT32_MAX);
            if (vertex) {
                h[12] = 208-48;
                h[20] = 1;
                h[36] = 192-144;
                h[41] = 1;
                h[46] = 0xffff0004;
                h[47] = 6;
                h[48] = 0x8000;
                h[52] = 0x00020900;
            }
            if (retained && vertex) {
                h[36] = h[41] = h[48] = 0;
                h[46] = 0xffff0000;
                h[47] = 2;
            }
            engine.write(header,std::bit_cast<std::array<uint8_t,sizeof(h)>>(h));
            engine.write(code,std::array<uint8_t,16>{});
            check(!registry.create(engine.memory(),output,header,code,all));
        }
        const std::array<Word,12> regs{0xc8,vertex_code>>8,0xc9,0,8,pixel_code>>8,9,0,0x8b,retained ? 8u : 16u,0xb,2};
        engine.write(0x26000,std::bit_cast<std::array<uint8_t,sizeof(regs)>>(regs));
        engine.write(buffers+16,std::bit_cast<std::array<uint8_t,16>>(
            std::array<Word,4>{stream,16<<16,16,0x5204}));
        f.emit({0xc0036300,0x26000,0,0x80000000,6});
        if (retained) {
            const auto write = [&](Word address, auto data) {
                engine.write(address,std::bit_cast<std::array<uint8_t,sizeof(data)>>(data));
            };
            write(buffers,std::array<Word,4>{buffers+0x200,8<<16,3,0x4022c});
            write(buffers+0x100,0u);
            write(buffers+0x200,std::array<float,6>{-1,-1,3,-1,-1,3});
            write(narrow,std::array<uint16_t,3>{0,1,2});
            constexpr Word attachment = 0x27000;
            const Words context{0x8e,15,0x8f,15,0x1c5,4,0x318,0x500,0x390,0,
                0x31b,0,0x31c,0x8828,0x31d,0,0x31e,0x48,0x31f,0,0x398,0,0x321,0,0x3a0,0,
                0x325,0,0x3a8,0,0x3b0,(127u<<14)|127,0x3b8,0x4dc6c000,
                0x203,0x10,0x204,0x01080000,0x205,0x240,0x2d5,0x02002000,0x292,2,0x1e0,0x20010001,
                0x10f,0x42800000,0x110,0x42800000,0x111,0xc2800000,0x112,0x42800000,
                0xc,0,0xd,0x800080,0x94,0,0x95,0x800080};
            engine.write(attachment,{reinterpret_cast<const uint8_t*>(context.data()),context.size()*4});
            f.emit({0xc0039f00,attachment,0,0x80000000,Word(context.size()/2),
                    0xc0047600,0x8c,buffers,0,buffers+0x100,0});
        } else f.emit({0xc0087600,0x8c,matrix,16<<16,4,0x5204,buffers,0,metadata,0});
    }
    for (Word j = 0; j < count; ++j) {
        f.emit({0xc0017600,compiler ? 0xcu : 0x8cu,j});
        if (retained) {
            f.emit({0xc0017a00,0x20000243,0x400,0xc0002f00,1,0xc0042700,3,narrow,0,3,0});
            continue;
        }
        // First draw of the next batch selects one mapped float4.
        // Subsequent draws use split-capable vertex inputs again.
        if (compiler && j==256) f.emit({0xc0047600,0x8c,matrix,16<<16,1,0x4dfac});
        // A direct vertex pair needs all five records, even though a
        // larger snapshot already covers this address in the first batch.
        if (compiler && j==257) f.emit({0xc0047600,0x8c,matrix,8<<16,5,0x4022c});
        if (compiler && j==258) f.emit({0xc0047600,0x8c,matrix,16<<16,4,0x5204});
        if (j == gpu::max_submission_resources) f.emit({0xc0036400,0xa000,0,0x80000000,1});
        const Word type = j == gpu::max_submission_resources ? 0x400u : 0x401u;
        engine.write(lists+8*j,std::bit_cast<std::array<uint8_t,8>>(std::array{0x243u,type}));
        f.emit({0xc0036400,lists+8*j,0,0x80000000,1, 0xc0002f00,2u<<(j%7)});
        // A direct draw uses the new width without replacing INDEX_BASE.
        if (type == 0x400) f.emit({0xc0042700,8,narrow,0,6,0});
        else f.emit({0xc0033500,6,1,6,0});
    }
    f.emit({0xc0039f00,cx,0,0x80000000,suffix[8],
            0xc0064900,0x528,0x60000000,label,0,0,0,0});
    const auto wait = w.size();
    f.emit({0xc0021018,handle,slot,0, 0xc0064900,0x528,0x60000000,label+8,0,0,0,0,
            0xc0004600,0x407, 0xc0004600,0x410, 0xc0004600,0x2e, 0xc0004600,0x2c});
    const size_t nop = w.size();
    const Word scratch = commands + 4*(nop+1);
    f.emit({0xc0081000,0,0,0,0,0,0,0,0,0,
            0xc0055000,0x40000000,0,0,scratch,0,4,
            0xc0064900,0x514,0x20000000,scratch,0,1,0,0,
            0xc0027904,0x342,0xc8010000,scratch,
            0xc0053c00,0x13,scratch,0,1,UINT32_MAX,0x19,
            0xc0017904,0x342,0xc8000000,
            0xc0065800,0x7fc0,0xfffffffe,0xff,1,0,0x19,0x103e0});
    // Reuse CX from the restore, change SH and NUM_INSTANCES for display.
    f.emit({0xc0036300,sh,0,0x80000000,6});
    w.insert(w.end(),suffix.begin()+f.pixel-10,suffix.begin()+f.pixel+18);
    f.emit({0xc0002f00,1});
    if (retained) f.emit({0xc0017a00,0x20000243,0x401});
    w.insert(w.end(),suffix.begin()+f.first,suffix.end());
    f.emit({0xc0064900,0x528,0x42000000,label+16,0,42,0,0});
    ScopedVideo retained_video;
    if (retained) {
        auto map = [&](Word at,Word n,Word physical) {
            engine.write(output,std::bit_cast<std::array<uint8_t,8>>(uint64_t(at)));
            check(!mappings.map(engine,{.rdi=output,.rsi=n,.rdx=0x32,.rcx=0x10,.r8=physical},all,all));
        };
        map(target,gpu::rgba_tiles(target,width,height).size,0x200000);
        map(mask,65536,0x600000);
        const Word stack=output+64, attr=output+96, entries=output+192;
        const auto port=retained_video.dispatch(engine,mappings,services::video_out_open_nid,{.rdi=255});
        check(port==1);
        check(!retained_video.dispatch(engine,mappings,services::video_attribute_nid,
            {.rsp=stack,.rdi=attr,.rsi=0x8000000000000000ULL,.rcx=width,.r8=height}));
        engine.write(entries,std::bit_cast<std::array<uint8_t,8>>(uint64_t(target)));
        check(!retained_video.dispatch(engine,mappings,services::video_buffers_nid,
            {.rsp=stack,.rdi=port,.rcx=entries,.r8=1,.r9=attr}));
        w[wait+1]=w[w.size()-13]=port;
    }
    auto observe = [&] {
        engine.write(commands,{reinterpret_cast<const uint8_t*>(w.data()),w.size()*4});
        return IndexedLiveInventory::capture(engine,mappings,registry,root,output+16,vm,false);
    };
    const auto inventory = observe();
    inventory.validate(engine);
    if (!retained) check(inventory.diagnostic().resources.size() == gpu::max_submission_resources &&
          inventory.memory().size() > count && inventory.diagnostic().resources.back().address < cx);
    if (compiler) {
        const IndexedCompilerWindows windows(inventory,target,width,height);
        const auto& bindings = windows.bindings();
        const auto owned = [&](uint64_t a, size_t n, bool) { return mappings.owns_virtual(a,n); };
        auto project = [&](size_t first, size_t local) {
            return windows.project(first,local,engine.memory(),registry,owned);
        };
        if (retained) {
            const auto raster = IndexedRasterQueue::initial();
            engine.write(output+16,std::bit_cast<std::array<uint8_t,16>>(
                std::array<Word,4>{commands,0,Word(w.size()),0}));
            ScopedWriteSet journal(engine,mappings,inventory,output+16,&vm,owned);
            auto work = capture_indexed_work(inventory,bindings.plan.dispatches,[&](auto pair) {
                return registry.verified_program(engine.memory(),pair,owned);
            });
            MixedDenseHandoff handoff(journal,work,bindings.plan);
            check(bindings.plan.dispatches.size()==1);
            handoff.stage(engine,mappings,inventory.diagnostic(),bindings.plan.dispatches.front());
            // Repeat through the production queue, using the generated
            // compiler fixture as the only external dependency.
            auto execute = [&](IndexedCompilerTools tools) {
                ScopedQueueRegisters registers;
                QueueCompletion completion(gpu::video_slot_count);
                IndexedDispatchAudit audit;
                auto load = [&](Word at) {
                    std::array<uint8_t,8> bytes{};
                    engine.read(at,bytes);
                    return std::bit_cast<uint64_t>(bytes);
                };
                auto unchanged = [&] {
                    check(!load(0x50000) && !load(mask) && !load(label) && !load(label+16) &&
                          retained_video.fresh_graphics() && !registers.vertex_present[0] &&
                          !audit.shared_flips && !audit.specialized_attempts);
                };
                auto submit = [&](const IndexedCompilerTools& config) {
                    IndexedLiveQueue queue(config,false,{},live_mixed_renderer(config));
                    return execute_scoped_indexed(engine,mappings,registry,retained_video,registers,root,
                        output+16,[&] { unchanged(); return 23ull; },owned,[&] { unchanged(); return 29ull; },
                        nullptr,vm,completion,&audit,queue);
                };
                auto reject_job = [&](const char* mode,std::string_view reason) {
                    auto stale=tools;
                    stale.spirv_val=mode;
                    try { submit(stale); check(false); }
                    catch (const std::runtime_error& e) { check(e.what()==reason); }
                    unchanged();
                };
                reject_job("/inventory","indexed_window_receipt_mismatch");
                reject_job("/late-state","indexed_window_receipt_mismatch");
                reject_job("/late-exit","indexed_compiler_failed");
                reject_job("/late-tail","invalid_indexed_receipt");
                const auto result=submit(tools);
                check(result.handle==1 && result.index==slot && audit.shared_flips==1 &&
                      !audit.specialized_attempts && retained_video.retired_surface_sequence(slot)==1 &&
                      retained_video.last_flip_ticks()==29 && completion.reserve(slot).slot_ticket==2);
                check(load(0x50000)==0xff00ff00ff00ff00ull && load(mask)==UINT64_MAX &&
                      load(label)==23 && load(label+16)==42 && registers.vertex_present[0] &&
                      registers.vertex[0]==matrix && registers.pixel[0]==texture>>8);
            };
            check_mixed_retained({inventory,bindings,raster.inherited(inventory.diagnostic()),
                std::span(bindings.plan.draws).first(count),work,journal,{},handoff,project},execute);
            return;
        }
        for (size_t ordinal : {255,256,257,481}) {
            const auto first = ordinal < 256 ? 0 : 256;
            const auto window = project(first,ordinal-first);
            const auto wire = indexed_context_wire(ordinal,window.pass,{});
            const auto decoded = decode_indexed_context(window.capture,ordinal,wire);
            check(decoded.draw==window.pass.draw && decoded.sh==window.pass.sh &&
                  decoded.cx==window.pass.cx && decoded.uc==window.pass.uc &&
                  decoded.index.address==window.pass.index.address &&
                  decoded.index.instances==window.pass.index.instances);
            const auto& frame = window.capture;
            check(window.ordinal == ordinal && window.pass.draw == bindings.plan.draws[ordinal] &&
                  window.pass.sh.at(12) == ordinal && window.pass.uc.at(0x24a) == (ordinal < 256 ? 7 : 0));
            check(frame.commands == root.commands && frame.origin == root.origin &&
                  frame.queue_id == root.queue_id && frame.sequence == root.sequence &&
                  frame.submit_pc == root.submit_pc && frame.resources.size() == 9);
            check(gpu::decode_submission(gpu::encode_submission(frame)) == frame);
            check(window.vertex_layout.direct_buffers[0] && !window.fragment_layout.direct_images.any());
            const auto extent = [&](Word address) {
                const auto it = std::ranges::find(frame.resources,address,&gpu::Resource::address);
                return it == frame.resources.end() ? size_t{} : it->bytes.size();
            };
            const size_t storage = ordinal==256 ? 16 : ordinal==257 ? 40 : 64;
            check(extent(matrix)==storage && !extent(texture) && !extent(cx) && !extent(lists));
            check(extent(vertex_header) == 224 && extent(pixel_header) == 224 &&
                  extent(vertex_code) == 16 && extent(pixel_code) == 16);
            check(extent(metadata) == 4 && extent(buffers+16) == 16);
            check(extent(ordinal == 256 ? narrow : indices+4) == (ordinal == 256 ? 12 : 24));
            check(extent(stream + (ordinal == 255 ? 144 : ordinal == 256 ? 0 : 32)) ==
                  (ordinal == 256 ? 16 : 64));
        }
        const auto reject_window = [&](std::string_view reason, auto&& operation) {
            try { operation(); }
            catch (const gpu::Error& e) { check(e.reason == reason); return; }
            check(false);
        };
        for (auto [first,local] : {std::pair{0,256}, {1,0}, {256,226}, {482,0}})
            reject_window("invalid_indexed_compiler_window",[&] { project(first,local); });
        reject_window("unowned_shader_code",[&] {
            windows.project(256,0,engine.memory(),registry,[](auto,auto,bool code) { return !code; });
        });
        auto sampled = bindings.prefix.front().passes.front();
        gpu::IndexedFetchLayout layout{};
        layout.direct_images.set(0);
        layout.direct_samplers.set(8);
        sampled.sh[0xb]=24;
        const std::array<Word,12> desc{0x500,0xc3800000,(127u<<14)|31,0x90900f2e,
            0,0x700000,0,0,0x612,0xfff000,0x06f00000,0};
        for (Word i=0;i<desc.size();++i) sampled.sh[0xc+i]=desc[i];
        size_t selected=0;
        auto verify_sample = [&] {
            indexed_detail::project_direct(sampled,false,layout,[&](auto address,auto bytes,auto role) {
                check(address==0x50000 && bytes==65536 && role==IndexedOperand::Source::mapping);
                ++selected;
            });
        };
        verify_sample();
        check(selected==1);
        for (auto reg : {0xb,0xf,0x14}) {
            const auto before=sampled.sh.at(reg);
            sampled.sh[reg]=0;
            reject_window("unverified_retained_descriptor",verify_sample);
            sampled.sh[reg]=before;
        }
        auto direct = bindings.prefix.at(1).passes.front();
        const auto vertex_layout = project(256,0).vertex_layout;
        auto verify_buffer = [&] {
            indexed_detail::project_direct(direct,true,vertex_layout,[&](auto address,auto bytes,auto role) {
                check(address==matrix && bytes==16 && role==IndexedOperand::Source::mapping);
            });
        };
        verify_buffer();
        for (auto reg : {0x8c,0x8d,0x8e,0x8f}) {
            const auto before=direct.sh.at(reg);
            direct.sh[reg]=reg==0x8c ? matrix+1 : reg==0x8d ? 4u<<16 : reg==0x8f ? 0x4bfacu : 0;
            reject_window("unverified_retained_descriptor",verify_buffer);
            direct.sh[reg]=before;
        }
        auto pairs = bindings.prefix.at(1).passes.at(1);
        gpu::IndexedFetchLayout storage_layout{};
        storage_layout.direct_buffers.set(0);
        pairs.sh[0xb] = 8;
        for (Word i=0;i<4;++i) pairs.sh[0xc+i] = pairs.sh.at(0x8c+i);
        auto reject_storage = [&](bool vertex) {
            reject_window("unverified_retained_descriptor",[&] {
                indexed_detail::project_direct(pairs,vertex,storage_layout,
                    [](auto,auto,auto) { check(false); });
            });
        };
        reject_storage(false); // The identical fragment descriptor is unsupported.
        pairs.sh[0x8d] = 16u<<16;
        reject_storage(true); // Two components require the matching stride.
        indexed_detail::CompilerRanges ranges(inventory,0);
        reject_window("missing_indexed_compiler_operand",[&] {
            ranges.select(matrix,40,IndexedOperand::Source::mapping);
        });
        reject_window("missing_indexed_compiler_operand",[&] {
            ranges.select(matrix,16,IndexedOperand::Source::vertex_input);
        });
        reject_window("missing_indexed_compiler_operand",[&] {
            ranges.select(matrix,32,IndexedOperand::Source::mapping);
        });
        reject_window("missing_indexed_compiler_operand",[&] {
            ranges.select(matrix,64,IndexedOperand::Source::shader_header);
        });
        reject_window("missing_indexed_compiler_operand",[&] {
            ranges.select(metadata,3,IndexedOperand::Source::mapping);
        });
        reject_window("missing_indexed_compiler_operand",[&] {
            ranges.select(metadata,4,IndexedOperand::Source::vertex_input);
        });
        for (size_t i = 0; i < gpu::max_submission_resources; ++i)
            ranges.select(lists+i*8,8,IndexedOperand::Source::register_table);
        reject_window("indexed_compiler_range_limit",[&] {
            ranges.select(lists+256*8,8,IndexedOperand::Source::register_table);
        });
        engine.write(pixel_code,std::array<uint8_t,1>{1});
        reject_window("changed_indexed_shader_code",[&] { project(256,0); });
        engine.write(vertex_header,std::array<uint8_t,1>{0});
        reject_window("changed_shader_header",[&] { project(0,0); });
        return;
    }
    const auto result = scoped_mixed_indexed_draws(inventory,target,width,height);
    check(result.plan.render_wait == wait && result.plan.pre_wait_count == count &&
          result.plan.draws.size() == count+2 && result.prefix.size() == 2);
    size_t ordinal = 0;
    for (const auto& batch : result.prefix) {
        check(batch.first_ordinal == ordinal && batch.passes.size() == std::min<size_t>(
            gpu::max_submission_resources,count-ordinal));
        for (const auto& pass : batch.passes) {
            check(pass.draw == result.plan.draws[ordinal] && pass.sh.at(0x8c) == ordinal &&
                  pass.uc.at(0x24a) == (ordinal < gpu::max_submission_resources ? 7 : 0) &&
                  pass.index.instances == (2u<<(ordinal%7)) && pass.index.count == 6);
            if (ordinal == gpu::max_submission_resources)
                check(pass.uc.at(0x243) == 0x400 && pass.index.first == 0 && pass.index.width == 2 &&
                      pass.index.capacity == 8 && pass.index.address == narrow && pass.index.bytes == 12);
            else
                check(pass.uc.at(0x243) == 0x401 && pass.index.first == 1 && pass.index.width == 4 &&
                      pass.index.capacity == 10 && pass.index.address == indices+4 && pass.index.bytes == 24);
            ++ordinal;
        }
    }
    check(ordinal == count && result.display.size() == 2);
    check(!indexed_detail::translated_display(result,false));
    for (const auto& draw : result.display)
        check(draw.offset == result.plan.draws[ordinal++] && draw.vertex.entry == vs_code+256 &&
              draw.fragment.entry == ps_code && draw.matrix_address == matrix && draw.texture[0] == 1);
    check(result.display[0].indices.size() == 6 && result.display[1].indices.size() == 3);
    // The display must be disjoint even from inputs outside the projection.
    auto set_target = [&](Word address) {
        for (auto i : {0u,8u}) // CB_COLOR0_BASE and its mirror
            engine.write(cx+8*i+4,std::bit_cast<std::array<uint8_t,4>>(address>>8));
    };
    set_target(narrow);
    const auto aliased = observe();
    try {
        (void)scoped_mixed_indexed_draws(aliased,narrow,width,height);
        check(false);
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "unsupported_scoped_indexed_draw");
    }
    set_target(target);
    // Late failures cannot return an earlier batch.
    auto reject_binding = [&] {
        const auto bad = observe();
        try { (void)scoped_mixed_indexed_draws(bad,target,width,height); }
        catch (const std::runtime_error& e) {
            check(std::string_view(e.what()) == "unsupported_scoped_indexed_draw");
            return;
        }
        check(false);
    };
    engine.write(uc+4,std::bit_cast<std::array<uint8_t,4>>(3u));
    reject_binding();
    engine.write(uc+4,std::bit_cast<std::array<uint8_t,4>>(4u));
    engine.write(cx+4,std::bit_cast<std::array<uint8_t,4>>((target>>8)+1));
    reject_binding();
    engine.write(cx+4,std::bit_cast<std::array<uint8_t,4>>(target>>8));
    mixed_live(engine,mappings,vm,registry,root,output,nop,wait,label,segmented);
    // Bound the aggregate number of register nodes across all batches.
    Words bank;
    for (Word reg = 0; reg < 0x400; ++reg) bank.insert(bank.end(),{reg,0});
    engine.write(0x20000,{reinterpret_cast<const uint8_t*>(bank.data()),bank.size()*4});
    w.insert(w.begin(),{0xc0039f00,0x20000,0,0x80000000,1024,
                        0xc0036300,0x20000,0,0x80000000,1024,
                        0xc0036400,0x20000,0,0x80000000,1024});
    for (auto j : {14,20,28,31}) w[15+nop+j] = scratch+15*4;
    const auto large = observe();
    try { (void)scoped_mixed_indexed_draws(large,target,width,height); }
    catch (const gpu::Error& e) {
        check(std::string_view(e.reason) == "indexed_binding_limit" && e.offset > result.plan.draws[256]);
        return;
    }
    check(false);
}

void split_matrix(bool declared) {
    Fixture f;
    auto& direct = f.capture;
    direct.origin = gpu::Origin::live;
    direct.commands.address = 0x24000;
    f.emit({0xc0064900,0x528,0x42000000,0x28000,0,42,0,0});
    bool independent = true;
    const auto offsets = scoped_feedback_offsets(direct,&independent);
    check(!independent && !offsets.first && !offsets.second);
    f.change(sh,0xc8,vs_code>>8);
    auto backend = cpu::unicorn();
    auto& engine = *backend;
    constexpr uint64_t output = 0x30000, page = services::ScopedVm::page;
    constexpr auto start = services::ScopedVm::base, tile = 4*page, at = start+tile-40;
    engine.map(output,page,6);
    services::ScopedMap mappings;
    services::ScopedVm vm;
    auto write = [&](uint64_t address, auto v) {
        engine.write(address,std::bit_cast<std::array<uint8_t,sizeof(v)>>(v));
    };
    auto reserve = [&](auto& owner, uint64_t address, size_t size) {
        write(output,address);
        check(!owner.reserve(engine.memory(),output,size,0x10,page));
    };
    reserve(vm,start,4*tile);
    auto map = [&](uint64_t address, size_t size, Word protection = 0x32) {
        write(output,address);
        check(!mappings.map(engine,{.rdi=output,.rsi=size,.rdx=protection,.rcx=0x10,
            .r8=address<start ? 0 : address-start+0x40000},
            [&](auto a,auto n) { return a<start || vm.contains(a,n); },[](auto,auto){return true;}));
    };
    map(0x10000,0x20000);
    // Install the 40-byte head after the 24-byte tail.
    map(start+tile,tile);
    map(start,tile);
    map(start+2*tile,page,2);
    write(0x20000,0x80000000u);
    services::ScopedShader registry;
    for (auto header : {vs_header,ps_header}) {
        const bool vs = header == vs_header;
        const auto code = vs ? vs_code : ps_code;
        auto& h = f.bytes(header);
        f.put(header,4,0);
        f.put(header,8,96-32);
        f.put(header,25,0);
        // Register fresh, unrelocated synthetic metadata. The declared
        // layout has a direct V# at word 0 and table pointers at 4 and 6.
        if (declared) {
            h.resize(224);
            f.put(header,16,224);
            f.put(header,2,112-8);
            f.put(header,28,168-112);
            f.put(header,39,11);
            std::fill_n(h.begin()+168,22,0xff);
        }
        if (vs && declared) {
            f.put(header,12,208-48);
            f.put(header,20,1);
            f.put(header,36,192-144);
            f.put(header,41,1);
            f.put(header,46,0xffff0004);
            f.put(header,47,6);
            f.put(header,48,0x8000);
        }
        engine.write(header,h);
        engine.write(code,f.bytes(code));
        check(!registry.create(engine.memory(),output,header,code,[](auto...){return true;}));
    }
    std::erase_if(direct.resources,[](const auto& r) { return r.address==matrix ||
        r.address==vs_header || r.address==ps_header || r.address==vs_code || r.address==ps_code; });
    auto& cmd = direct.commands.words;
    auto descriptor_at = [&](uint64_t address) {
        cmd[f.pixel-8] = Word(address);
        cmd[f.pixel-7] = Word(address>>32) | (16u<<16);
    };
    auto observe = [&](auto& capture, const services::ScopedVm* owner, std::string_view failure = {}) {
        ScopedResourceState state;
        resource_detail::Snapshotter observer(engine,mappings,capture,registry,state,nullptr);
        auto result = owner ? observer.display_dependencies(*owner,offsets.first,offsets.second) : observer.indexed_dependencies();
        check(result.overflow.empty());
        if (failure.empty()) check(result.missing.empty());
        else check(result.missing.size()==1 && result.first_failure==failure);
        return result.missing;
    };
    descriptor_at(start+2*tile-40);
    auto denied = direct;
    observe(denied,&vm,"denied_indexed_vertex_buffer");
    descriptor_at(start+3*tile-40);
    auto gap = direct;
    observe(gap,&vm,"unmapped_indexed_vertex_buffer");
    descriptor_at(at);
    services::ScopedVm adjacent;
    reserve(adjacent,start,tile);
    reserve(adjacent,start+tile,tile);
    std::array<uint8_t,64> expected_bytes{};
    for (size_t i=0;i<64;++i) expected_bytes[i] = uint8_t(i+1);
    engine.write(at,expected_bytes);
    engine.write(direct.commands.address,{reinterpret_cast<const uint8_t*>(cmd.data()),cmd.size()*4});
    const auto original = direct;
    auto strict = original;
    observe(strict,nullptr,"missing_indexed_dependency");
    observe(direct,&vm);
    check(plan_scoped_indexed(direct).draws.size()==2);
    const auto draws = f.bind();
    check(draws.size()==2);
    for (const auto& draw : draws)
        check(draw.matrix_address==at && std::ranges::equal(draw.vertex_uniform,expected_bytes));
    // Cached matrix bytes confer neither reservation nor ordinary read access.
    auto cached = direct;
    observe(cached,&adjacent,"unreserved_indexed_vertex_buffer");
    // A second pass sees the matrix in submission.resources instead of
    // the local cache. WAIT_REG_MEM64 needs its own single mapping either way.
    for (bool enriched : {false,true}) for (bool before : {false,true}) {
        for (unsigned offset : {32u,36u,40u}) {
            auto mixed = enriched ? direct : original;
            auto& p = mixed.commands.words;
            const auto wait = at+offset;
            p.insert(before ? p.begin() : p.end(),{0xc0079300,0x10,Word(wait),Word(wait>>32),0,0,0,0,0});
            const bool crossing = offset==36;
            const auto missing = observe(mixed,&vm,crossing ? "missing_indexed_dependency" : "");
            if (crossing) check(missing.front().address==wait && missing.front().bytes==8);
            check(mixed.resources == direct.resources);
        }
    }
    auto overlap = original;
    overlap.resources.push_back({at+60,std::vector<uint8_t>(8)});
    observe(overlap,&vm,"indexed_vertex_snapshot_failed");
    auto alias_commands = original;
    alias_commands.commands.address = at+40;
    observe(alias_commands,&vm,"indexed_vertex_snapshot_failed");
    engine.protect_gpu_only(start+tile,page);
    auto inaccessible = original;
    observe(inaccessible,&vm,"indexed_vertex_snapshot_failed");
    engine.protect_data(start+tile,page,6);
    auto deny = [&](const char* reason, auto action) {
        try { action(); check(false); }
        catch (const std::runtime_error& e) { check(std::string_view(e.what()) == reason); }
    };
    std::array<uint8_t,64> bytes{};
    ScopedWriteSet ok(engine,mappings,direct,output,&vm);
    deny("invalid_scoped_image_input",[&] { ok.read_ordered_image(at,bytes); });
    ok.protect_vertex_matrix(at,draws.front().vertex_uniform);
    ok.commit();
    constexpr uint64_t label = start+128;
    const auto value = std::bit_cast<std::array<uint8_t,8>>(uint64_t{99});
    auto unchanged = [&] {
        std::array<uint8_t,8> current{};
        check(engine.memory().read(label,current)==cpu::CopyResult::ok && current==std::array<uint8_t,8>{});
    };
    write(label,uint64_t{0});
    enum Cause { content, reservation, generation };
    for (auto cause : {content,reservation,generation}) {
        auto owner = vm;
        ScopedWriteSet stale(engine,mappings,direct,output,&owner);
        stale.protect_vertex_matrix(at,draws.front().vertex_uniform);
        stale.stage(label,value);
        if (cause==content) write(at+63,uint8_t{0});
        if (cause==reservation) check(!owner.munmap(start,4*tile));
        if (cause==generation) map(start+3*tile,page);
        deny(cause==generation ? "stale_scoped_mapping" : "stale_indexed_vertex_buffer",[&] { stale.commit(); });
        unchanged();
        write(at+63,expected_bytes.back());
    }
    ScopedWriteSet alias(engine,mappings,direct,output,&vm);
    alias.protect_vertex_matrix(at,draws.front().vertex_uniform);
    deny("scoped_write_input_alias",[&] { alias.stage(at+40,value); });
    if (!declared) return;

    // A declared storage V# crosses the same mapping boundary as the
    // matrix, but has five records and requires its own exact input proof.
    auto root = original;
    for (const auto& r : root.resources) engine.write(r.address,r.bytes);
    root.resources.clear();
    auto& words = root.commands.words;
    const auto descriptor = output+16;
    const auto owned = [&](uint64_t a,size_t n,bool) { return mappings.owns_virtual(a,n); };
    auto capture = [&](uint64_t address) {
        words[f.pixel-8] = Word(address);
        words[f.pixel-7] = Word(address>>32) | (16u<<16);
        engine.write(root.commands.address,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
        write(descriptor,root.commands.address);
        write(descriptor+8,uint64_t(words.size()));
        return IndexedLiveInventory::capture(engine,mappings,registry,root,descriptor,vm,false,0,0,owned);
    };
    auto journal = [&](const auto& inputs,const auto& owner) {
        return ScopedWriteSet(engine,mappings,inputs,descriptor,&owner,owned);
    };
    auto error = [&](std::string_view reason, auto action) {
        try { action(); check(false); }
        catch (const gpu::Error& e) {
            check(reason == e.reason);
            if (reason.ends_with("vertex_buffer")) check(e.offset == f.first);
        }
    };
    // Exercise the production resolver with the exact descriptor proven
    // by the compiler window. Generic image reads still require one owner.
    auto resolve = [&](const auto& inputs, ScopedWriteSet& journal, gpu::IndexedAttachment attachment) {
        IndexedCompilerWindows windows(inputs,target,width,height,true);
        const auto window = windows.project(0,0,engine.memory(),registry,owned);
        const auto& pass = window.pass;
        gpu::CompiledDraw draw{root.queue_id,root.sequence,Word(pass.draw),0,pass.index.count};
        draw.vertex={.stage=gpu::CompiledStage::vertex,.guest_entry=vs_code,.runtime_abi=14,
            .bindings={{0,0,gpu::CompiledBindingKind::storage_buffer,gpu::CompiledBindingRole::guest_buffers,
                        1,false,{words.begin()+f.pixel-8,words.begin()+f.pixel-4},{16},{0},{false},{false}}},
            .push_constants=std::vector<uint8_t>(20),.memory_offset_dword=4,.shader_data_dwords=5};
        draw.vertex.vertex_attributes={{0,4,0,4,{vertices,40u<<16,6,0x4dfac}}};
        draw.vertex.shader_data_user_words={0,1,2,3};
        std::memcpy(draw.vertex.push_constants.data(),words.data()+f.pixel-8,16);
        draw.fragment={.stage=gpu::CompiledStage::fragment,.guest_entry=ps_code,.runtime_abi=14};
        IndexedPassRequest request{window.capture,pass,0,attachment,{},{journal,attachment,pass.draw},{}};
        return gpu::indexed_resources::Resolver(indexed_binding_inputs(request,draw)).resolve();
    };
    {
        const auto matrix_input = capture(at);
        check(matrix_input.operands().contains({at,64,IndexedOperand::Source::split_matrix}));
        error("invalid_indexed_vertex_buffer",[&] {
            journal(matrix_input,vm).read_ordered_vertex(at,bytes,f.first);
        });
        auto generic = journal(matrix_input,vm);
        deny("invalid_scoped_image_input",[&] { generic.read_ordered_image(at,bytes); });
        auto valid = journal(matrix_input,vm);
        const auto bound = resolve(matrix_input,valid,{.color={target,256}});
        check(bound.vertex.size()==1 && std::ranges::equal(bound.vertex.front(),expected_bytes));
        valid.commit();

        // A disjoint pending write is legal, but a stale matrix must
        // invalidate the whole submission before the label is published.
        auto stale = journal(matrix_input,vm);
        stale.stage(label,value);
        resolve(matrix_input,stale,{.color={target,256}});
        write(at+63,uint8_t{0});
        error("stale_indexed_dependency",[&] { stale.commit(); });
        unchanged();
        write(at+63,expected_bytes.back());
    }
    words[f.pixel-6] = 5;
    words[f.pixel-5] = 0x5204;
    std::array<uint8_t,80> expected{}, actual{};
    for (size_t i=0;i<expected.size();++i) expected[i]=uint8_t(3*i+1);
    check(!mappings.covers_virtual(start+3*tile-40,actual.size()));
    error("missing_indexed_dependency",[&] { capture(start+3*tile-40); });
    check(mappings.covers_virtual(start+2*tile-40,actual.size()) &&
          !engine.gpu_readable(start+2*tile-40,actual.size()));
    error("missing_indexed_dependency",[&] { capture(start+2*tile-40); });
    root.commands.address = at+40;
    error("missing_indexed_dependency",[&] { capture(at); });
    root.commands.address = original.commands.address;
    engine.write(at,expected);
    const auto inputs = capture(at);
    check(!mappings.owns_virtual(at,actual.size()) &&
          inputs.operands().contains({at,actual.size(),IndexedOperand::Source::vertex_input}));
    deny("invalid_scoped_image_input",[&] { journal(inputs,vm).read_ordered_image(at,actual); });
    error("invalid_indexed_vertex_buffer",[&] {
        journal(inputs,vm).read_ordered_vertex(at,std::span(actual).first(76),f.first);
    });
    error("invalid_indexed_vertex_buffer",[&] {
        ScopedWriteSet diagnostic(engine,mappings,inputs.diagnostic(),descriptor,&vm);
        diagnostic.read_ordered_vertex(at,actual,f.first);
    });
    error("unreserved_indexed_vertex_buffer",[&] {
        journal(inputs,adjacent).read_ordered_vertex(at,actual,f.first);
    });
    {
        ScopedWriteSet untyped(engine,mappings,root,descriptor,&vm);
        untyped.stage(at+40,value);
        error("invalid_indexed_vertex_buffer",[&] { untyped.read_ordered_vertex(at,actual,f.first); });
        deny("closed_scoped_write_set",[&] { untyped.commit(); });
    }
    deny("scoped_write_input_alias",[&] { journal(inputs,vm).stage(at+40,value); });
    {
        auto j = journal(inputs,vm);
        j.stage(label,value);
        write(at+79,uint8_t{0});
        error("stale_indexed_vertex_buffer",[&] { j.read_ordered_vertex(at,actual,f.first); });
        deny("closed_scoped_write_set",[&] { j.commit(); });
        unchanged();
        write(at+79,expected.back());
    }
    for (bool revoke : {false,true}) {
        auto owner = vm;
        auto j = journal(inputs,owner);
        j.stage(label,value);
        j.read_ordered_vertex(at,actual,f.first);
        check(actual == expected);
        if (revoke) {
            check(!owner.munmap(start,4*tile));
            deny("stale_scoped_copy_reservation",[&] { j.commit(); });
        } else {
            write(at,uint8_t{0});
            error("stale_indexed_dependency",[&] { j.commit(); });
            write(at,expected.front());
        }
        unchanged();
    }
    // Exercise the production resolver and ordered pass reader. A generic
    // image read would reject this exact vertex operand at the boundary.
    auto feedback = journal(inputs,vm);
    deny("indexed_pass_self_alias",[&] { resolve(inputs,feedback,{.color={at+40,8}}); });
    deny("indexed_pass_self_alias",[&] { resolve(inputs,feedback,{.keys={at,8}}); });
    auto success = journal(inputs,vm);
    const auto resources = resolve(inputs,success,{.color={target,256}});
    check(resources.vertex.size()==1 && std::ranges::equal(resources.vertex.front(),expected));
    success.stage(label,value);
    unchanged();
    success.commit();
    std::array<uint8_t,8> published{};
    engine.read(label,published);
    check(published == value);
}
}

int main(int argc, char** argv) try {
    // Optional cross-build check using indexed_stage_request_test --write-window.
    if ((argc==4 || argc==6) && std::string_view(argv[1])=="--compiled-window") {
        auto read=[](const char* path) {
            std::ifstream in(path,std::ios::binary);
            check(bool(in));
            return std::vector<uint8_t>(std::istreambuf_iterator<char>(in),{});
        };
        const auto capture=gpu::decode_submission(read(argv[2]));
        const auto context=read(argv[3]);
        const auto tools=argc==6 ? indexed_live_tools(argv[4],argv[5]) : indexed_live_tools();
        check(tools.has_value());
        IndexedWindowBatch batch(*tools,255,2,{});
        auto pass=decode_indexed_context(capture,256,context);
        const auto vs=indexed_detail::program(capture,pass.sh,true,pass.draw);
        const auto ps=indexed_detail::program(capture,pass.sh,false,pass.draw);
        for (size_t ordinal : {255,256}) {
            auto current=pass;
            if (ordinal==255) current.draw-=5;
            const auto wire=indexed_context_wire(ordinal,current,{});
            const gpu::IndexedPairRequest request{ordinal,current.draw,current.index,current.uc.at(0x24a),
                vs.entry,ps.entry,current.cx.at(0x8e),current.cx.at(0x8f),current.cx.at(0x1c5)};
            const auto pair=batch.compile(capture,request,wire);
            check(pair.draw.packet_word_offset==current.draw && pair.draw.vertex_count==current.index.count);
        }
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--display") {
        display_window(true);
        display_window(true,true);
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--retained") {
        mixed_bindings(true,true);
        return 0;
    }
    for (auto name : {"PS5_INDEXED_FIRST_DRAW","PS5_INDEXED_SPIRV_VAL","PS5_INDEXED_TRANSLATE_STAGE"})
        check(!unsetenv(name));
    check(!indexed_live_tools());
    const auto automatic = indexed_live_tools("/tools","/store");
    check(automatic && automatic->first_draw == "/tools/compiler-x86-build/first_draw" &&
          automatic->spirv_val == "/tools/spirv-tools-build/tools/spirv-val" &&
          automatic->translate_stage == "/tools/metal-build/translate_stage" &&
          automatic->translation_cache == "/store/indexed");
    check(!setenv("PS5_INDEXED_FIRST_DRAW","/override",1));
    const auto partial = indexed_live_tools("/tools","/store");
    check(partial && partial->first_draw == "/override" && partial->spirv_val.empty() &&
          partial->translate_stage.empty() && partial->translation_cache.empty());
    check(!unsetenv("PS5_INDEXED_FIRST_DRAW"));
    display_window(false);
    check_array_texture();
    mixed_bindings(true);
    mixed_bindings();
    mixed_bindings(false,false,true);
    split_matrix(true);
    split_matrix(false);
    indexed_intervals();
    feedback_context();
    feedback_interval();
    // Metadata-selected fetches follow each validated table index, unlike
    // the immediate descriptor used by the clip-space program.
    const gpu::IndexedVertex dynamic{false, 0};
    check(dynamic.accepts_stream(0) && dynamic.accepts_stream(31) && !dynamic.accepts_stream(32));
    reject([](Fixture& x) { x.put(metadata, 2, 0x62022); }, "invalid_attribute_metadata");
    reject([](Fixture& x) { x.put(metadata, 1, 0x4042021); }, "invalid_attribute_metadata");
    prepared_draws();
    gpu::indexed_fragment_cases();
    test_mask_draw({0x007fc07f, 0x90990f2e, 0x700090, 4, gpu::scoped_mip_bytes});
    test_mask_draw({0x003fc07f, 0x90990f2e, 0x700090, 6, gpu::scoped_rect_mip_bytes});
    test_mask_draw({0x001fc01f, 0x90970f2e, 0x700070, 9, gpu::scoped_small_mip_bytes});
    {
        Fixture mixed;
        auto& stream = mixed.capture.commands.words;
        Words prefix{0xc00c7600, 0x240};
        prefix.resize(14, 0x20);
        Fixture restore;
        auto& words = restore.capture.commands.words;
        words.insert(words.begin(), prefix.begin(), prefix.end());
        check(restore.bind().size() == 2);
        prefix.insert(prefix.end(), {0xc0031500, 128, 128, 1, 0x41, 0xc0004600, 0x407,
                                     0xc0065800, 0, UINT32_MAX, 0xff, 0, 0, 0x19, 0x103c0});
        stream.insert(stream.begin(), prefix.begin(), prefix.end());
        indexed_detail::Bank bank;
        const auto bound = scoped_indexed_draws(mixed.capture, handle, slot, target,
                                                width, height, &bank, std::array<size_t,1>{14});
        check(bound.size() == 2 && bound.front().offset == mixed.first + prefix.size() &&
              bank.at(0x24b) == 0x20);
        reject([&](Fixture& x) { x.capture = mixed.capture; });
    }
    {
        Fixture mixed;
        Words prefix{0xc0039f00, 0, 0, 0x80000000, 0,
                     0xc0036300, sh, 0, 0x80000000, 1, 0xc0087600, 0x240};
        prefix.resize(20, 0x20);
        prefix.insert(prefix.end(), {0xc0031500, 4, 1, 1, 0x41,
                                     0xc0039f00, cx, 0, 0x80000000, 1,
                                     0xc0004600, 0x407, 0xc0065800, 0, UINT32_MAX, 0xff, 0, 0, 0x19, 0x103e0});
        auto& stream = mixed.capture.commands.words;
        stream.insert(stream.begin(), prefix.begin(), prefix.end());
        indexed_detail::Bank bank;
        const auto bound = scoped_indexed_draws(mixed.capture, handle, slot, target,
                                                width, height, &bank, std::array<size_t,1>{20});
        check(bound.size() == 2 && bound.front().offset == mixed.first + prefix.size() &&
              bank.at(0x247) == 0x20);
    }
    Fixture f;
    const auto before = f.capture;
    indexed_detail::Bank final_sh;
    const auto draws = scoped_indexed_draws(f.capture, handle, slot, target, width, height, &final_sh);
    check(final_sh.at(0xc8) == (vs_code+256)>>8 && final_sh.at(8) == ps_code>>8);
    check(final_sh.at(0x8c) == matrix && final_sh.at(12) == texture>>8 && final_sh.at(24) == controls);
    check(f.capture == before && draws.size() == 2);
    const auto& a = draws[0];
    const auto& b = draws[1];
    check(a.offset == f.first && b.offset == f.second);
    check(a.indices == Words{0,2,1,1,2,3} && b.indices == Words{2,1,0});
    {
        Fixture reordered;
        auto& w = reordered.capture.commands.words;
        std::rotate(w.begin()+f.first-10, w.begin()+f.first-3, w.begin()+f.first);
        w.erase(w.begin()+f.second, w.begin()+f.second+5);
        w.insert(w.begin()+f.second, {0xc0042700,3,indices+7*4,0,3,0});
        const auto bound = reordered.bind();
        check(bound.size() == 2 && bound[0].indices == a.indices && bound[1].indices == b.indices);
        check(std::ranges::equal(bound[1].vertices, b.vertices));
    }
    check(a.vertices.size() == 160 && a.vertices.data() == f.bytes(vertices+80).data());
    check(b.vertices.size() == 120 && b.vertices.data() == a.vertices.data()+40);
    for (const auto& d : draws) {
        check(d.mask_address == mask && d.mask_bytes == 4*4096);
        check(std::ranges::equal(d.vertex_uniform, f.bytes(matrix)));
        check(std::ranges::equal(d.fragment_uniform, f.bytes(controls)));
        check(std::ranges::equal(d.texture, std::array<uint8_t,4>{1,2,3,4}));
        check(d.vertex.instructions().size() == 16 && d.vertex.instructions().data() == f.bytes(vs_code).data()+256);
        check(d.fragment.instructions().size() == 16 && d.fragment.instructions().data() == f.bytes(ps_code).data());
    }
    reject([](Fixture& x) { x.capture.commands.words[2] = 1; });
    reject([](Fixture& x) { x.capture.commands.words[x.flip+1]++; });
    reject([](Fixture& x) { x.capture.commands.words[x.flip+2]++; });
    reject([](Fixture& x) { x.capture.commands.words.pop_back(); });
    reject([](Fixture& x) { x.put(predicate,1,1); });
    reject([](Fixture& x) { x.capture.commands.words[x.second+2]++; });
    reject([](Fixture& x) { x.capture.commands.words[x.first-1] = 0x440; });
    reject([](Fixture& x) { x.change(uc,0x24a,1); }, "invalid_attribute_stream");
    reject([](Fixture& x) { x.change(cx,0x318,0); });
    reject([](Fixture& x) { x.change(cx,0x31f,0); });
    reject([](Fixture& x) { x.change(cx,0x31f,(mask>>8)+1); });
    reject([](Fixture& x) { x.change(cx,0x31f,target>>8); });
    reject([](Fixture& x) { x.change(cx,0x31f,matrix>>8); });
    reject([](Fixture& x) { x.change(cx,0x31c,0x8028); });
    reject([](Fixture& x) { x.change(cx,0x200,1); });
    reject([](Fixture& x) { x.change(cx,0x1e0,0x65010104); }); // additive RGB
    reject([](Fixture& x) { x.change(cx,0x1e0,0x61010504); }); // additive alpha
    reject([](Fixture& x) { x.change(cx,0x8e,7); }); // no alpha write
    reject([](Fixture& x) { x.change(cx,0x8f,7); }); // no alpha export
    reject([](Fixture& x) { x.change(cx,0x323,1); }); // unsupported clear color
    reject([](Fixture& x) { x.change(cx,0x324,1); });
    reject([](Fixture& x) { x.change(cx,0x192,1); });
    reject([](Fixture& x) { x.change(cx,0x111,0); });
    reject([](Fixture& x) { x.change(cx,0x95,0); });
    constexpr Word extent = (height << 16) | width;
    for (Word reg : {0x81u, 0x90u}) {
        Fixture full;
        full.scissors(0, 0, extent, reg);
        check(full.bind().size() == 2);
        reject([&](Fixture& x) { x.scissors(1, 0, extent, reg); });
        reject([&](Fixture& x) { x.scissors(0, 0x80000001, extent, reg); });
        reject([&](Fixture& x) { x.scissors(0, 0, extent-1, reg); });
        reject([&](Fixture& x) { x.scissors(0, 0, extent-65536, reg); });
        reject([&](Fixture& x) { x.scissors(0, 0, extent | 0x8000, reg); });
        reject([&](Fixture& x) { x.scissors(0, 0, extent, reg, false); });
    }
    reject([](Fixture& x) { x.change(sh,0xb,0x1e); });
    reject([](Fixture& x) { x.put(vs_header,8,vs_header+104); });
    reject([](Fixture& x) { x.put(ps_header,26,10); });
    reject([](Fixture& x) {
        std::erase_if(x.capture.resources, [](const auto& r) { return r.address == ps_header; });
    }, "missing_indexed_fragment_header");
    reject([](Fixture& x) { x.bytes(vs_code).resize(256); }, "invalid_indexed_vertex_code");
    reject([](Fixture& x) { x.capture.commands.words[x.pixel+10] = 0; });
    reject([](Fixture& x) { x.bytes(texture).pop_back(); }, "missing_range");
    reject([](Fixture& x) { x.bytes(controls).pop_back(); }, "missing_range");
    reject([](Fixture& x) { x.bytes(matrix).pop_back(); }, "missing_range");
    reject([](Fixture& x) { x.bytes(vertices+80).pop_back(); }, "missing_range");
    reject([](Fixture& x) { x.put(indices,9,6); }, "invalid_attribute_stream");
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
} catch (const gpu::Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
}
