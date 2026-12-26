#include "gpu/indexed_stream.hpp"
#include "gpu/indexed_streams.hpp"

#include <array>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

namespace {
constexpr Word header = 0x10000, code = 0x20000, table = 0x30000, attrs = 0x40000;
constexpr Word indices = 0x50000, instances = 0x60000;
constexpr Address selected = 0x100000020ull;
constexpr std::string_view mismatch = "indexed_vertex_binding_mismatch";

void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("indexed stream assertion at " + std::to_string(line));
}

void split_identity() {
    const std::vector<uint8_t> frame(257,0x41), ranges(258,0x92);
    const auto bytes = indexed_identity(frame,ranges);
    const auto parts = indexed_identity_parts(bytes,true);
    check(parts.frame.data() == bytes.data()+13 && parts.ranges.data() == bytes.data()+21+frame.size());
    check(std::ranges::equal(parts.frame,frame) && std::ranges::equal(parts.ranges,ranges));
    check(indexed_identity(parts.frame,parts.ranges) == bytes);
    const auto plain = indexed_identity_parts(frame,false);
    check(plain.frame.data() == frame.data() && plain.frame.size() == frame.size() && plain.ranges.empty());
    const auto empty = indexed_identity({},{});
    const auto split = indexed_identity_parts(empty,true);
    check(split.frame.empty() && split.ranges.empty());
    auto fails = [](std::span<const uint8_t> bad, std::string_view reason, bool extended = true) {
        try { (void)indexed_identity_parts(bad,extended); }
        catch (const Error& e) { check(e.reason == reason); return; }
        throw std::runtime_error("accepted malformed indexed identity");
    };
    for (size_t n : std::array<size_t,4>{5,12,13+frame.size()+7,bytes.size()-1})
        fails(std::span(bytes).first(n),"truncated_indexed_identity");
    fails(std::span(bytes).first(4),"invalid_indexed_identity");
    auto bad = bytes;
    bad[4] ^= 1;
    fails(bad,"invalid_indexed_identity");
    for (size_t offset : std::array<size_t,2>{5,13+frame.size()}) {
        bad = bytes;
        bad[offset+7] = 0xff;
        fails(bad,"invalid_capture_file_size");
    }
    bad = bytes;
    bad.push_back(0);
    fails(bad,"trailing_indexed_identity");
    fails(std::vector<uint8_t>(max_submission_bytes+1),"invalid_capture_file_size",false);
}

IndexedDrawStep step(Word width, Word base = 1, Word first_instance = 0) {
    const std::array<Word,4> uc{0x24a,base,0x24b,first_instance};
    const std::array<Snapshot,1> memory{{{0x70000,{reinterpret_cast<const uint8_t*>(uc.data()),sizeof(uc)}}}};
    const Word type = width == 2 ? 0x400 : 0x401;
    std::vector<Word> words{
        0xc0036400,0x70000,0,0x80000000,2,
        0xc0027600,0xc8,code>>8,0,
        0xc0097600,0x8b,16,0,0,0,0,table,0,attrs,0,
        0xc0002f00,1,0xc0012600,indices,0,0xc0001300,4,0xc0017a00,0x20000243,type,
        0xc0033500,3,1,3,0};
    if (!width) {
        words.resize(words.size()-15);
        words.insert(words.end(),{0xc0002f00,5,0xc0017a00,0x20000243,0x400,0xc0012d00,3,2});
    }
    auto queue = CommandReducer{}.reduce_indexed({words,memory},0x80000);
    return std::get<IndexedDrawStep>(queue.steps.at(0));
}

struct Fixture {
    SubmissionCapture capture{};
    CompiledModule vertex{};
    IndexedDrawStep draw;

    explicit Fixture(Word width = 2) : draw(step(width)) {
        // Relocated primitive, two sparse semantics and distinct V# slots.
        std::array<Word,52> h{};
        h[0]=0x34333231; h[1]=0x18; h[2]=header+96; h[4]=code;
        h[8]=header+184; h[12]=header+176; h[16]=sizeof(h); h[17]=16;
        h[20]=2; h[22]=2u<<16; h[23]=2; h[24]=header+152; h[35]=11;
        h[42]=4; h[43]=6; h[44]=2; h[45]=5;
        h[46]=0xc8; h[47]=code>>8; h[48]=0xc9;
        auto add = [&](Address address, auto words) {
            const auto* p = reinterpret_cast<const uint8_t*>(words.data());
            capture.resources.push_back({address,{p,p+sizeof(words)}});
        };
        add(header,h);
        add(code,std::array<Word,4>{0xbf810000});
        if (width == 2) add(indices,std::array<uint16_t,4>{99,3,1,2});
        else add(indices,std::array<Word,4>{99,3,1,2});
        // float3 at byte 4 crosses the low address word. Its table format
        // overrides the raw descriptor. Instance zero needs just one float.
        add(attrs+8,std::array<Word,1>{3 | (74u<<7) | (2u<<5) | (4u<<14)});
        add(attrs+20,std::array<Word,1>{1 | (1u<<26)});
        add(table+48,std::array<Word,4>{0xfffffffc,16u<<16,5,0x5204});
        add(table+16,std::array<Word,4>{instances,4u<<16,1,0x14204});
        add(selected,std::array<Word,11>{11,12,13,0,21,22,23,0,31,32,33});
        add(instances,std::array<Word,1>{42});
        vertex.stage = CompiledStage::vertex;
        vertex.guest_entry = code;
        // Deliberately reverse reflection order. The shader consumes only
        // two lanes of the float3 but the stream still needs all 12 bytes.
        vertex.vertex_attributes = {{5,4,1,1,{instances,4u<<16,1,0x14204}},
                                    {2,4,0,2,{0,(16u<<16)|1,5,0x4a3ac}}};
    }

    IndexedStreams resolve() const {
        std::vector<Snapshot> memory;
        for (const auto& r : capture.resources) memory.push_back({r.address,r.bytes});
        return indexed_streams(capture,draw,vertex,memory);
    }
};

void positive(Word width) {
    Fixture f(width);
    const auto out = f.resolve();
    check(out.base == 1 && out.minimum == 2 && out.maximum == 4);
    check(out.indices.data() == f.capture.resources[2].bytes.data()+width &&
          out.indices.size() == 3*width && out.indices[0] == 3 && out.indices[width] == 1);
    check(out.streams.size() == 2);
    const auto& pos = out.streams[0];
    check(pos.location == 2 && pos.format == 74 && pos.stride == 16 && !pos.instance);
    check(pos.address == selected && pos.prefix == 32 && pos.bytes.size() == 44 &&
          pos.bytes[0] == 11 && pos.bytes[40] == 33);
    const auto& instance = out.streams[1];
    check(instance.location == 5 && instance.format == 20 && instance.stride == 4 && instance.instance);
    check(instance.address == instances && !instance.prefix && instance.bytes.size() == 4 &&
          instance.bytes[0] == 42);
}

void reject(auto mutate, std::string_view reason = mismatch) {
    Fixture f;
    mutate(f);
    try { (void)f.resolve(); }
    catch (const Error& e) {
        check(reason == e.reason);
        if (reason == mismatch) check(e.offset == f.draw.indices.draw_offset);
        return;
    }
    throw std::runtime_error("accepted invalid indexed stream");
}

void bounded_half2() {
    auto configure = [](Fixture& f, Word select = 2, Word records = 5) {
        // The attribute supplies half2 and offset, the table supplies OOB_SELECT.
        const Word attr = 3 | (29u<<7) | (1u<<5) | (4u<<14);
        std::memcpy(f.capture.resources[3].bytes.data(),&attr,sizeof(attr));
        const std::array<Word,4> raw{0xfffffffc,16u<<16,records,(select<<28)|0x5204};
        std::memcpy(f.capture.resources[5].bytes.data(),raw.data(),sizeof(raw));
        auto& binding = f.vertex.vertex_attributes[1];
        binding.guest_descriptor[2] = records;
        binding.guest_descriptor[3] = (select<<28)|0x1d22c;
        f.capture.resources[7].bytes.resize(36);
    };
    for (Word width : {2u,4u}) {
        Fixture f(width);
        configure(f);
        const auto out = f.resolve();
        const auto& s = out.streams.front();
        check(s.format == 29 && s.stride == 16 && !s.instance && !s.zero_fetch &&
              s.address == selected && s.prefix == 32 && s.bytes.size() == 36 &&
              s.bytes.data() == f.capture.resources[7].bytes.data());
    }
    for (Word select : {1u,3u})
        reject([&](Fixture& f) { configure(f,select); }, "unsupported_indexed_vertex_format");
    for (Word records : {0u,4u})
        reject([&](Fixture& f) { configure(f,2,records); });
    reject([&](Fixture& f) {
        configure(f);
        f.vertex.vertex_attributes[1].guest_descriptor[3] = 0x1d22c;
    });
    reject([&](Fixture& f) {
        configure(f);
        f.capture.resources[7].bytes.pop_back();
    }, "missing_range");
}

void zero_record_vertex() {
    // Keep the instance stream backed. Only the non-instance V# is empty.
    auto configure = [](Fixture& f, Word stride = 16, Address address = selected,
                        Word control = 0x4dfac, bool instance = false, Word offset = 0) {
        const Word attr = 3u | (offset<<14) | (Word(instance)<<26);
        const std::array<Word,4> descriptor{
            Word(address), (stride<<16) | Word(address>>32), 0, control};
        auto& resources = f.capture.resources;
        std::memcpy(resources[3].bytes.data(),&attr,sizeof(attr));
        std::memcpy(resources[5].bytes.data(),descriptor.data(),sizeof(descriptor));
        resources.erase(resources.begin()+7);
        auto& binding = f.vertex.vertex_attributes[1];
        binding.fetch_index = Word(instance);
        binding.format_components = 4;
        binding.guest_descriptor.assign(descriptor.begin(),descriptor.end());
        binding.guest_descriptor[0] += offset;
    };
    for (Word stride : {16u,2052u,16380u}) {
        Fixture f;
        configure(f,stride);
        const auto out = f.resolve();
        check(out.base == 1 && out.minimum == 2 && out.maximum == 4 && out.streams.size() == 2);
        const auto& stream = out.streams.front();
        check(stream.zero_fetch && !stream.instance && stream.location == 2 && stream.format == 77);
        check(stream.stride == 16 && !stream.address && !stream.prefix && !stream.tail &&
              stream.bytes.size() == 16 &&
              std::ranges::all_of(stream.bytes,[](uint8_t byte) { return byte == 0; }));
        const auto& backed = out.streams.back();
        check(!backed.zero_fetch && backed.instance && backed.address == instances &&
              backed.bytes.size() == 4 && backed.bytes.front() == 42);
    }
    {
        Fixture f;
        configure(f,32,selected,0x4022c,false,16);
        f.vertex.vertex_attributes[1].format_components = 2;
        const auto result = f.resolve();
        check(result.streams.front().zero_fetch && result.streams.front().format == 77);
    }
    for (Word stride : {0u,18u,16384u})
        reject([&](Fixture& f) { configure(f,stride); });
    reject([&](Fixture& f) { configure(f,16,0); });
    reject([&](Fixture& f) { configure(f,16,selected+2); });
    reject([&](Fixture& f) { configure(f,16,selected,0x4dfac,true); });
    reject([&](Fixture& f) { configure(f,32,selected,0x4dfac,false,20); });
    reject([&](Fixture& f) { configure(f,16,selected,0x38fac); });
    for (size_t i=0; i<4; ++i)
        reject([&](Fixture& f) {
            configure(f,4096);
            f.vertex.vertex_attributes[1].guest_descriptor[i] ^= 1;
        });
    for (Word select : {1u,2u,3u})
        reject([&](Fixture& f) { configure(f,16,selected,0x4dfac | (select<<28)); },
               "unsupported_indexed_vertex_format");
}
}

int main() {
    split_identity();
    zero_record_vertex();
    bounded_half2();
    positive(2);
    positive(4);
    for (Word format : {27u,29u,57u,60u}) {
        Fixture f;
        const Word components = (format == 27 || format == 29) ? 2 : 4;
        const Word attr = 3 | (format<<7) | ((components-1)<<5) | (4u<<14);
        std::memcpy(f.capture.resources[3].bytes.data(), &attr, sizeof(attr));
        auto& binding = f.vertex.vertex_attributes[1];
        binding.guest_descriptor[3] = (format<<12) | (components == 2 ? 0x22c : 0xfac);
        binding.format_components = components;
        f.capture.resources[7].bytes.resize(36);
        auto streams = f.resolve();
        check(streams.streams[0].format == format && streams.streams[0].bytes.size() == 36);
        f.capture.resources[7].bytes.pop_back();
        reject([&](Fixture& other){ other = f; }, "missing_range");
    }
    auto multi = [](Fixture& f) {
        f.draw.indices.instances = 5;
        f.capture.resources[6].bytes[8] = 5;
        f.vertex.vertex_attributes[0].guest_descriptor[2] = 5;
        f.capture.resources[8].bytes.resize(20, 7);
    };
    // Automatic packets need vertex and instance streams, no index memory.
    auto automatic = [&](Fixture& f) {
        multi(f);
        f.draw = step(0,2);
        f.capture.resources.erase(f.capture.resources.begin()+2);
    };
    Fixture generated;
    automatic(generated);
    const auto consecutive = generated.resolve();
    check(generated.draw.indices.automatic && consecutive.indices.empty() &&
          consecutive.base == 2 && consecutive.minimum == 2 && consecutive.maximum == 4);
    check(consecutive.streams.size() == 2 && consecutive.streams[0].prefix == 32 &&
          consecutive.streams[0].bytes.size() == 44 && consecutive.streams[1].bytes.size() == 20);
    reject([&](Fixture& f) { automatic(f); f.draw.indices.address = indices; });
    reject([&](Fixture& f) { automatic(f); f.draw.indices.width = 4; });
    reject([&](Fixture& f) { automatic(f); f.draw.indices.count = 4; });
    reject([&](Fixture& f) { automatic(f); f.draw = step(0,2,1); });
    reject([&](Fixture& f) { automatic(f); f.capture.resources.back().bytes.pop_back(); }, "missing_range");
    // Fully unbound direct offsets permit a shader driven only by IDs.
    // Both the relocated header and reflection must agree about the absence.
    auto no_tables = [&](Fixture& f) {
        automatic(f);
        f.capture.resources.resize(2);
        std::fill_n(f.capture.resources.front().bytes.begin()+152,22,0xff);
        f.vertex.vertex_attributes.clear();
    };
    Fixture ids;
    no_tables(ids);
    const auto id_only = ids.resolve();
    check(id_only.streams.empty() && id_only.indices.empty() &&
          id_only.base == 2 && id_only.minimum == 2 && id_only.maximum == 4);
    reject([&](Fixture& f) { no_tables(f); f.capture.resources.front().bytes[168]=0; });
    reject([&](Fixture& f) { no_tables(f); f.vertex.vertex_attributes.push_back({}); });
    reject([&](Fixture& f) { no_tables(f); f.draw = step(2); });
    Fixture expanded;
    multi(expanded);
    auto out = expanded.resolve();
    check(out.streams[1].bytes.size() == 20 && out.streams[1].bytes[19] == 7 &&
          out.streams[0].bytes.size() == 44 && out.indices.size() == 6);
    // A packed normalized color consumes one dword per instance.
    auto color = [&](Fixture& f) {
        multi(f);
        const Word attr = 1 | (1u<<26) | (56u<<7) | (3u<<5);
        std::memcpy(f.capture.resources[4].bytes.data(), &attr, sizeof(attr));
        auto& input = f.vertex.vertex_attributes[0];
        input.format_components = 4;
        input.guest_descriptor[3] = 0x38fac;
    };
    Fixture colors;
    color(colors);
    const auto normalized = colors.resolve();
    check(normalized.streams[1].format == 56 && normalized.streams[1].bytes.size() == 20 &&
          normalized.streams[1].stride == 4 && normalized.streams[1].instance);
    reject([&](Fixture& f) { color(f); f.capture.resources[8].bytes.pop_back(); }, "missing_range");
    reject([](Fixture& f) { f.draw.indices.instances = 0; });
    colors.draw.indices.instances = 32;
    colors.vertex.vertex_attributes[0].guest_descriptor[2] = 14;
    colors.capture.resources[6].bytes[8] = 14;
    colors.capture.resources[8].bytes.resize(128, 55);
    const auto padded = colors.resolve();
    const auto& stream = padded.streams.at(1);
    check(stream.bytes.size() == 56 && stream.tail == 72);
    std::array<uint8_t,128> backing;
    backing.fill(0xff);
    stream.write_padded(backing);
    check(backing[55] == 55 && std::ranges::all_of(std::span(backing).last(72), [](auto b){ return !b; }));
    check(colors.capture.resources[8].bytes[56] == 55);
    auto shortened = [&](Fixture& f) {
        color(f);
        f.draw.indices.instances = 32;
        f.vertex.vertex_attributes[0].guest_descriptor[2] = 14;
        f.capture.resources[6].bytes[8] = 14;
        f.capture.resources[8].bytes.resize(56, 55);
    };
    Fixture exact;
    shortened(exact);
    const auto exact_streams = exact.resolve();
    check(exact_streams.streams[1].bytes.size() == 56 && exact_streams.streams[1].tail == 72);
    reject([&](Fixture& f) { shortened(f); f.capture.resources[8].bytes.pop_back(); }, "missing_range");
    reject([&](Fixture& f) { shortened(f); f.draw.indices.instances = (1u << 22) + 1; });
    reject([](Fixture& f) { f.draw.indices.instances = 2; f.capture.resources[6].bytes[8] = 0; });
    for (Word select : {1u, 2u, 3u})
        check(!indexed_instance_records(32,14,select << 28,0));
    check(!indexed_instance_records(32,14,0,4));
    reject([](Fixture& f) { f.draw.indices.instances = UINT32_MAX; });
    reject([&](Fixture& f) { multi(f); f.capture.resources[8].bytes.pop_back(); }, "missing_range");
    reject([](Fixture& f) { f.vertex.stage = CompiledStage::fragment; });
    reject([](Fixture& f) { f.vertex.guest_entry += 256; });
    reject([](Fixture& f) { f.vertex.vertex_attributes.pop_back(); });
    reject([](Fixture& f) { f.vertex.vertex_attributes[0].location = 2; });
    reject([](Fixture& f) { f.vertex.vertex_attributes[1].components = 3; });
    reject([](Fixture& f) { f.vertex.vertex_attributes[0].format_components = 0; });
    reject([](Fixture& f) { f.vertex.vertex_attributes[1].format_components = 4; });
    reject([](Fixture& f) { f.vertex.vertex_attributes[0].fetch_index = 0; });
    reject([](Fixture& f) { f.vertex.vertex_attributes[1].guest_descriptor[1] ^= 1; });
    reject([](Fixture& f) { f.capture.resources[0].bytes[180] = 2; });
    reject([](Fixture& f) { f.capture.resources[0].bytes[168] = 7; });
    reject([](Fixture& f) { f.draw = step(2,1,1); });
    reject([](Fixture& f) { f.draw = step(2,UINT32_MAX); });
    reject([](Fixture& f) { f.draw.indices.bytes--; });
    reject([](Fixture& f) { f.capture.resources[2].bytes[2] = 4; });
    reject([](Fixture& f) { f.capture.resources[3].bytes[2] = 2; }); // float3 spills past stride
    reject([](Fixture& f) { f.capture.resources[6].bytes[12] = 0; }, "unsupported_indexed_vertex_format");
    for (size_t i = 2; i < 9; ++i)
        reject([i](Fixture& f) { f.capture.resources[i].bytes.pop_back(); }, "missing_range");
    reject([](Fixture& f) { f.capture.resources.push_back({selected+4,{0}}); }, "overlapping_snapshot");
}
