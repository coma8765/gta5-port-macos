#include "scoped_resources.hpp"
#include "gpu/indexed_user_data.hpp"
#include <cstring>
#include <iostream>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool value, int line = __builtin_LINE()) {
    if (!value) throw std::runtime_error("capture assertion at " + std::to_string(line));
}
}

void scalar_mesh_inputs() {
    using Word = uint32_t;
    using Access = std::pair<uint64_t,size_t>;
    constexpr uint64_t table = 0x200030000ull, selectors = 0x300040000ull;
    const std::array<Word,4> users{Word(table),2,Word(selectors),3};
    const std::array<Word,12> loads{
        0xf4040405,0xfa000000, // s[16:17] from s[10:11]
        0xbf8cc07f,
        0x87149f11,0x8f158414,0xf4080604,21u<<25,
        0x87169f10,0x8f178416,0xf4080704,23u<<25,0xbf810000};
    auto observe = [&](auto code, size_t words, gpu::MeshReadPolicy policy = gpu::MeshReadPolicy::automatic) {
        std::vector<Access> trace;
        const std::array<Word,4> values{0x102,0x305,0,0};
        gpu::mesh_scalar_reads(code,std::span(users).first(words),
            [&](uint64_t a,size_t n) {
                trace.emplace_back(a,n);
                return std::span(reinterpret_cast<const uint8_t*>(values.data()),n);
            },policy);
        return trace;
    };
    const std::vector<Access> expected{{selectors,8},{table+80,16},{table+32,16}};
    check(observe(loads,4)==expected);
    // The merged shader may interleave scalar buffer loads with
    // selector arithmetic. Their destinations remain unknown after wait.
    for (Word op : {11u,12u}) {
        auto with_buffer = [&](Word dst) {
            std::vector<Word> code(loads.begin(),loads.begin()+3);
            code.insert(code.end(),{0xf4000000u | (op<<18) | (dst<<6) | 4u,0xfa000000,0xbf8cc07f});
            code.insert(code.end(),loads.begin()+3,loads.end());
            return observe(code,4);
        };
        check(with_buffer(48)==expected);
        check(with_buffer(8)==std::vector<Access>{{selectors,8}});
        check(with_buffer(16)==std::vector<Access>{{selectors,8}});
        check(with_buffer(100)==std::vector<Access>{{selectors,8}});
    }
    // Shift the loaded selector in-place through VCC_LO. The later
    // wide buffer read neither aliases it nor resolves its own data.
    const std::array<Word,11> scalar{
        0xf4001005,0xfa000000,0xf4300804,0xfa000000,0xbf8cc07f,
        0x876a9f40,0xf42c1404,0xfa000000,0x8f6a846a,0xf4081304,106u<<25};
    check(observe(scalar,4)==std::vector<Access>{{selectors,4},{table+32,16}});
    // A forward conditional and unconditional edge meet at a fresh
    // selector load. Each block must establish its own offset provenance.
    const auto indexed = gpu::MeshReadPolicy::indexed;
    std::vector<Word> flow(130,0xbf800000);
    flow.insert(flow.end(),{0xbf860004,0xd54a0000,0x040200ff,0x12345678,0xbf820003,
                            0x7c0800f9,0x06869880,0x87ea147e});
    const auto start = flow.size();
    flow.insert(flow.end(),scalar.begin(),scalar.end());
    flow[start+1] |= 8;
    check(observe(flow,4).empty());
    check(observe(flow,4,indexed)==std::vector<Access>{{selectors+8,4},{table+32,16}});
    auto forbidden = [&](size_t at, Word x) {
        auto bad = flow;
        bad[at] = x;
        check(observe(bad,4,indexed).empty());
    };
    forbidden(130,0xbf860002); // join inside a VOP3 literal
    forbidden(130,0xbf86fffe); // backwards edge
    forbidden(130,0xbf820004); // dead fallthrough
    forbidden(136,0x06868a80); // SDWA replaces the selector pointer
    forbidden(start+1,0xfa000002); // unaligned
    forbidden(start+1,0xfa000080); // too far
    forbidden(start+1,0xfa1ffffc); // negative
    auto vcc = flow;
    vcc.insert(vcc.begin()+start,{0xf4241a84,0xfa000000,0xbf8cc07f});
    check(observe(vcc,4,indexed)==std::vector<Access>{{selectors+8,4},{table+32,16}});
    vcc[start]=0xf4281a84; // X4 cannot fit VCC
    check(observe(vcc,4,indexed).empty());
    auto unmasked = flow;
    unmasked[start+5]=0x876a8f40;
    check(observe(unmasked,4,indexed)==std::vector<Access>{{selectors+8,4}});
    auto bypass = flow;
    bypass.insert(bypass.begin()+start,0xbf840005); // branch skips a selector load
    check(observe(bypass,4,indexed)==std::vector<Access>{{selectors+8,4}});
    auto clobber = flow;
    clobber[136]=0x06868880; // one arm overwrites the descriptor pointer
    check(observe(clobber,4,indexed)==std::vector<Access>{{selectors+8,4}});
    check(observe(loads,3).empty());
    const std::array<Word,4> descriptor{0x4000,0x100005,4,0x5204};
    const std::array<Word,4> wide{0x4000,0x400005,13,0x5204};
    check(!gpu::mesh_vertex_range(wide));
    const auto range = gpu::mesh_vertex_range(wide,indexed);
    check(range && range->address==0x500004000ull && range->bytes==13*64);
    auto narrow = wide;
    narrow[1]=0x80005;
    check(!gpu::mesh_vertex_range(narrow));
    const auto short_range = gpu::mesh_vertex_range(narrow,indexed);
    check(short_range && short_range->bytes==13*8);
    const std::array<Word,4> buffer{0x4004,0x100005,17,0x4dfac};
    const auto merged = gpu::indexed_mesh_merged_buffer(buffer);
    check(merged && merged->address==0x500004004ull && merged->bytes==17*16);
    check(!gpu::indexed_mesh_merged_buffer(wide));
    check(!gpu::indexed_mesh_merged_buffer(std::span(buffer).first(3)));
    const std::vector<Word> joined{0xbfa00001,0x92fe8002,0xbf0d8602,0xbefe06c1,
        0xbf880002,0xbf810000,0xbf810000,0xbf8c007f,0xbf800000,0xbfa00001,
        0xbefe04c1,0x9384ff02,0x50018,0xd7650005,0x100c1,0x7e060280,0xb06800a0,
        0xf40c0200,0xfa000000,0xf4080400,0xfa000020};
    auto prove = [&](auto code,uint64_t p) {
        std::array<uint8_t,48> storage{};
        int calls=0;
        bool valid = gpu::indexed_mesh_merged_reads(code,p,[&](uint64_t a,size_t bytes) {
            check(a==table && bytes==48);
            ++calls;
            return std::span(storage);
        });
        check(calls==int(valid));
        return valid;
    };
    check(prove(joined,table));
    check(!prove(joined,table+1));
    check(!prove(joined,(uint64_t{1}<<48)-44));
    for (size_t i=0; i<joined.size(); ++i) check(!prove(std::span(joined).first(i),table));
    for (size_t i : {1,4,11,17,18,19,20}) {
        auto broken = joined;
        broken[i] ^= (i==1 || i==11 ? 0x40000 : i==4 ? 2 : 1);
        check(!prove(broken,table));
    }
    auto oversized = wide;
    oversized[2]=gpu::max_submission_bytes/64+1;
    check(!gpu::mesh_vertex_range(oversized,indexed));
    auto vertices = [&](auto code, auto v) {
        const std::array<Word,2> indices{2,5};
        std::vector<Access> reads;
        gpu::mesh_scalar_reads(code,users,[&](uint64_t a,size_t n) -> std::span<const uint8_t> {
            if (a==selectors) return {reinterpret_cast<const uint8_t*>(indices.data()),8};
            if (a==table+80 || a==table+32) return {reinterpret_cast<const uint8_t*>(v.data()),16};
            reads.emplace_back(a,n);
            return {};
        });
        return reads;
    };
    check(vertices(loads,descriptor)==std::vector<Access>(2,{0x500004000ull,64}));
    for (auto bad : {0u,1u,2u,3u}) {
        auto v = descriptor;
        v[bad] = std::array<Word,4>{3,0x200005,UINT32_MAX,0}[bad];
        check(vertices(loads,v).empty());
    }
    auto other = loads;
    other[3]=0x87148f11;
    other[7]=0x87168f10;
    check(vertices(other,descriptor).empty());
    for (Word unsupported : {0xc7000000u, 0x7c0000f9u}) {
        std::vector<Word> wide{unsupported};
        if (unsupported==0x7c0000f9u) wide.push_back(0);
        wide.insert(wide.end(),loads.begin(),loads.end());
        check(observe(wide,4).empty());
    }
    auto broken = loads;
    broken[2]=0xbf800000; // no wait
    check(observe(broken,4)==std::vector<Access>{{selectors,8}});
    broken = loads;
    broken[2]=0xbf810000; // no search past termination
    check(observe(broken,4)==std::vector<Access>{{selectors,8}});
    broken = loads;
    broken[3]=0x87089f11; // overwrite original table base
    broken[4]=0x8f158408;
    check(observe(broken,4)==std::vector<Access>{{selectors,8}});
}

int main() try {
    scalar_mesh_inputs();
    constexpr uint32_t slot = 0x100000, base = 0x40000000, code = base + 4096;
    constexpr uint32_t label = base + 64, indices = base + 128, table = base + 192;
    constexpr uint32_t vdesc = base + 256, vertices = base + 512, texture = base + 65536;
    constexpr uint32_t target = base + 131072, large = base + 262144, header = slot + 128;
    auto engine = cpu::unicorn();
    engine->map(slot, 0x4000, 6);
    auto write = [&](uint64_t address, auto value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    services::ScopedMap mappings;
    auto all = [](uint64_t, uint64_t) { return true; };
    write(slot, uint64_t(base));
    check(!mappings.map(*engine, {.rdi=slot, .rsi=8<<20, .rdx=0x32, .rcx=0x10}, all, all));
    write(label, uint64_t(77));
    write(indices, uint64_t(99));
    write(table, std::array<uint32_t, 8>{8, code >> 8, 9, 0, 0x94, vdesc, 0x95, 0});
    write(vdesc, std::array<uint32_t, 8>{vertices, 32<<16, 4, 0x4dfac,
                                        vertices+16, 32<<16, 4, 0x38fac});
    write(vertices, uint32_t(87));
    write(texture, uint32_t(61));
    write(target, uint32_t(62));
    write(large, uint32_t(63));
    // Invented pixel metadata with one relocated SH program pair.
    std::array<uint32_t, 28> blob{};
    blob[0] = 0x34333231;
    blob[1] = 0x18;
    blob[8] = 96-32;
    blob[16] = sizeof(blob);
    blob[17] = 16;
    blob[22] = 1u << 16;
    blob[23] = 2;
    blob[24] = 8;
    blob[26] = 9;
    write(header, blob);
    write(code, uint32_t(0xbf810000));
    services::ScopedShader shaders;
    check(!shaders.create(engine->memory(), slot+8, header, code, [](auto...) { return true; }));

    auto make = [=](std::vector<uint32_t> words) {
        return gpu::SubmissionCapture{gpu::Origin::live, 1, 1, 0x7000, {base+8192, std::move(words)}, {}, {}, {}};
    };
    // Occlusion WRITE_DATA clears 256 bytes. The two 248-byte EVENT_WRITEs
    // at +0 and +8 share that snapshot, while RELEASE_MEM owns a distinct
    // adjacent qword. Capture must retain the pre-submit bytes throughout.
    {
        constexpr uint32_t end = base + (8u << 20);
        std::array<uint8_t,256> counters{};
        for (size_t i = 0; i < counters.size(); ++i) counters[i] = uint8_t(255-i);
        constexpr std::array<uint8_t,8> completion{8,7,6,5,4,3,2,1};
        for (uint32_t query : {base + 32768, end - 256}) {
            const bool released = query + 256 < end;
            write(query,counters);
            if (released) write(query+256,completion);
            std::vector<uint32_t> words{0xc0423700,0x40100200,query,0};
            words.resize(68,0);
            words.insert(words.end(),{
                0xc0024600,0x139,query,0,
                0xc0002f00,1,0xc0012600,indices,0,0xc0001300,3,
                0xc0017a00,0x20000243,0x400,0xc0033500,3,0,3,0,
                0xc0024600,0x139,query+8,0,
                0xc0064900,0x06200514,0x40000000,query+256,0,1,0,0});
            auto capture = make(std::move(words));
            const auto ranges = capture_resources(*engine,mappings,capture,shaders);
            check(ranges.overflow.empty() && capture.resources.size() == (released ? 3u : 2u));
            auto exact = [&](uint32_t address, const auto& expected) {
                const auto it = std::ranges::find(capture.resources,address,&gpu::Resource::address);
                check(it != capture.resources.end() && std::ranges::equal(it->bytes,expected));
                std::array<uint8_t,sizeof(expected)> live{};
                engine->read(address,live);
                check(live == expected);
            };
            exact(query,counters);
            if (released) {
                check(ranges.missing.empty());
                exact(query+256,completion);
            } else {
                check(ranges.missing.size() == 1 && ranges.missing.front().address == end &&
                      ranges.missing.front().bytes == 8);
            }
        }
    }
    // A registered primitive declares its tables at the end of a 24-word
    // user bank. Only the effective vertex interval belongs in the snapshot.
    {
        constexpr uint32_t vh = header + 256, vc = code + 256;
        constexpr uint32_t descriptors = base + 1024, attr = base + 1152, stream = base + 1280;
        std::array<uint32_t, 52> vertex{};
        vertex[0] = 0x34333231;
        vertex[1] = 0x18;
        vertex[2] = 96-8;
        vertex[8] = 184-32;
        vertex[12] = 176-48;
        vertex[16] = sizeof(vertex);
        vertex[17] = 16;
        vertex[20] = 2;
        vertex[22] = 2u << 16;
        vertex[23] = 2;
        vertex[24] = 152-96;
        vertex[35] = 11;
        vertex[42] = 20;
        vertex[43] = 22;
        vertex[44] = 0;
        vertex[45] = 1;
        vertex[46] = 0xc8;
        vertex[48] = 0xc9;
        write(vh, vertex);
        services::ScopedShader registry;
        check(!registry.create(engine->memory(), slot+16, vh, vc, [](auto...) { return true; }));
        write(attr, std::array<uint32_t,2>{0,0});
        write(descriptors, std::array<uint32_t,4>{stream, 16u<<16, 8, 0x5204});
        write(stream+32, uint32_t(0x23));
        write(indices+16, std::array<uint16_t,3>{1,3,2});
        std::vector<uint32_t> words{
            0xc0027600,0xc8,vc>>8,0, 0xc0017900,0x242,4, 0xc0017900,0x24a,1,
            0xc0197600,0x8b,48};
        words.resize(words.size()+20);
        words.insert(words.end(),{descriptors,0,attr,0, 0xc0012600,indices+16,0,
                                   0xc0017a00,0x20000243,0x400, 0xc0033500,3,0,3,0});
        auto capture = make(words);
        auto ranges = capture_resources(*engine, mappings, capture, registry);
        check(ranges.missing.empty() && ranges.overflow.empty());
        const auto selected = std::ranges::find(capture.resources, stream+32, &gpu::Resource::address);
        check(selected != capture.resources.end() && selected->bytes.size() == 48 && selected->bytes[0] == 0x23);
        auto typed = words;
        const std::array<uint32_t,12> buffers{
            base+2048,16u<<16,5,0x5204, base+2176,4u<<16,4,0x1d22c, base+2240,4u<<16,8,0x39fac};
        std::ranges::copy(buffers,typed.begin()+13);
        typed.insert(typed.begin(), {0xc0097600,0xb,16,texture>>8,0xc3800000,0x1fc01f,
                                     0x90900f2e,0,0x700000,0,0});
        auto inputs = make(typed);
        const auto observed = capture_resources(*engine,mappings,inputs,registry);
        check(observed.missing.empty());
        auto extent = [&](uint32_t at, size_t n) {
            auto it = std::ranges::find(inputs.resources, at, &gpu::Resource::address);
            check(it != inputs.resources.end() && it->bytes.size() == n);
        };
        extent(base+2048,80);
        extent(base+2176,16);
        extent(base+2240,32);
        extent(texture,65536);
        {
            // Only the automatic GS route observes the registered entry.
            constexpr uint32_t src = base+3200;
            write(src,std::array<uint32_t,2>{7,9});
            write(vc,std::array<uint32_t,4>{0xf4040404,0xfa000000,0xbf810000,0});
            std::vector<uint32_t> mesh{0xc0027600,0xc8,vc>>8,0,
                0xc0037600,0x8b,4,src,0,0xc0016900,0x2d5,0x2030,
                0xc0017900,0x242,6,0xc0017900,0x24a,0,
                0xc0002f00,1,0xc0017a00,0x20000243,0x400,0xc0012d00,4,2};
            inputs=make(mesh);
            capture_resources(*engine,mappings,inputs,registry);
            extent(src,8);
            mesh[11]=0x2010;
            inputs=make(mesh);
            capture_resources(*engine,mappings,inputs,registry);
            check(std::ranges::find(inputs.resources,src,&gpu::Resource::address)==inputs.resources.end());
            write(vc,std::array<uint32_t,4>{});
        }
        {
            // Independent per-vertex and per-instance streams. The vertex
            // base selects records 1..4 while instance IDs start at zero.
            constexpr uint32_t instances = base+1536;
            write(attr, std::array<uint32_t,2>{0,(1u<<26)|1});
            write(descriptors+16, std::array<uint32_t,4>{instances,8u<<16,9,0x4022c});
            write(instances+16, uint32_t(0x47));
            auto automatic = typed;
            automatic.resize(automatic.size()-11); // remove index base, type and draw
            automatic.insert(automatic.end(),{0xc0017900,0x242,6,
                0xc0002f00,3,0xc0017a00,0x20000243,0x400,0xc0012d00,4,2});
            inputs = make(automatic);
            const auto out = capture_resources(*engine,mappings,inputs,registry);
            check(out.missing.empty() && out.overflow.empty());
            extent(stream+16,64);
            extent(instances,24);
            extent(texture,65536);
            auto absent = [&](uint32_t at) {
                check(std::ranges::find(inputs.resources,at,&gpu::Resource::address) == inputs.resources.end());
            };
            absent(indices+16);
            auto truncated = automatic;
            truncated[2] = 14; // stale last texture word
            inputs = make(truncated);
            capture_resources(*engine,mappings,inputs,registry);
            absent(texture);
            extent(stream+16,64);
            auto oversized = automatic;
            oversized[oversized.size()-7] = UINT32_MAX;
            inputs = make(oversized);
            bool limited = false;
            try { capture_resources(*engine,mappings,inputs,registry); }
            catch (const gpu::Error& e) { limited = std::string_view(e.reason) == "capture_index_limit"; }
            check(limited && inputs.resources.empty());
            for (bool standalone : {false,true}) {
                auto bad = automatic;
                if (standalone) bad.erase(bad.end()-8,bad.end()-3);
                else bad.back() ^= 1;
                inputs = make(bad);
                capture_resources(*engine,mappings,inputs,registry);
                absent(stream+16);
                absent(instances);
            }
            write(attr, std::array<uint32_t,2>{0,0});
        }
        // The declared indexed fetch path bounds complete PS T#s by RSRC2.
        constexpr uint32_t sampled_keys = base+0x50000;
        auto sampled = [&](uint32_t format, uint32_t control, bool dcc) {
            auto packet = typed;
            packet[4] = (format<<20) | (3u<<30);
            packet[6] = control;
            if (dcc) {
                packet[9] = 0x6b0000;
                packet[10] = sampled_keys>>16;
            }
            inputs = make(packet);
            const auto out = capture_resources(*engine,mappings,inputs,registry);
            check(out.missing.empty() && out.overflow.empty());
            extent(texture,65536);
            if (dcc) extent(sampled_keys,4096);
            packet[2] = 14; // Last descriptor word is outside the live bank.
            inputs = make(packet);
            capture_resources(*engine,mappings,inputs,registry);
            for (auto address : {texture,sampled_keys})
                check(std::ranges::find(inputs.resources,address,&gpu::Resource::address) == inputs.resources.end());
        };
        sampled(7,0x90900204,false);
        sampled(56,0x90000f2e,false);
        sampled(130,0x90900f2e,false);
        sampled(22,0x91800204,false);
        sampled(5,0x91800204,false);
        sampled(56,0x91b00f2e,false);
        sampled(130,0x91b00f2e,false);
        sampled(56,0x91b00f2e,true);
        sampled(130,0x91b00f2e,true);
        {
            // A linear BGRA8 or R32_FLOAT sample can span mappings only on full 64 KiB
            // boundaries. The same cached bytes cannot authorize a split WAIT.
            constexpr uint32_t image = base + (12u << 20), mid = image + 32768;
            for (uint32_t offset : {0u,32768u,65536u}) {
                write(slot,uint64_t(image+offset));
                check(!mappings.map(*engine,{.rdi=slot,.rsi=32768,.rdx=0x32,.rcx=0x10,
                    .r8=(20u<<20)+offset},all,all));
            }
            write(slot,uint64_t(base));
            write(mid-4,uint32_t(0x11223344));
            write(mid,uint32_t(0x55667788));
            // Both direct VS buffers and the selected vertex stream cross
            // adjacent GPU mappings. Table reads and wait operands do not
            // gain split access, even on a cache hit.
            auto split_input = [&](uint32_t at, uint32_t control, bool wait) {
                auto packet = words;
                if (control) {
                    const std::array<uint32_t,4> d{at,4u<<16,9,control};
                    std::ranges::copy(d,packet.begin()+13);
                } else {
                    // Effective indices [2,4] select precisely three float3s.
                    write(descriptors,std::array<uint32_t,4>{at-24,12u<<16,8,0x5204});
                    write(attr,std::array<uint32_t,2>{0x2540,0x2540});
                }
                if (wait) packet.insert(packet.end(),{0xc0079300,0x10,mid-4,0,0,0,0,0,0});
                inputs = make(packet);
                const auto out = capture_resources(*engine,mappings,inputs,registry);
                check(out.overflow.empty());
                return out.missing;
            };
            for (uint32_t control : {0x1d22cu,0x39facu,0u}) {
                constexpr uint32_t at = mid-16;
                check(!mappings.owns_virtual(at,36) && mappings.covers_virtual(at,36));
                check(split_input(at,control,false).empty());
                extent(at,36);
                const auto it = std::ranges::find(inputs.resources,at,&gpu::Resource::address);
                check(it->bytes[15] == 0x11 && it->bytes[16] == 0x88);
                const auto wait = split_input(at,control,true);
                check(wait.size() == 1 && wait[0].address == mid-4 && wait[0].bytes == 8);
                constexpr uint32_t gap = image+3*32768-16;
                const auto missing = split_input(gap,control,false);
                check(missing.size() == 1 && missing[0].address == gap && missing[0].bytes == 36);
                check(std::ranges::find(inputs.resources,gap,&gpu::Resource::address) == inputs.resources.end());
            }
            write(descriptors,std::array<uint32_t,4>{stream,16u<<16,8,0x5204});
            write(attr,std::array<uint32_t,2>{0,0});
            auto tiled_array = [&](uint32_t layers, bool wait) {
                std::vector<uint32_t> packet{0xc0087600,0x0c,image>>8,0xc3800000,0xfc00f,
                    0xd0500f2e,layers-1,0x700000,0,0,0xc0012d00,3,2};
                if (wait) packet.insert(packet.end(),{0xc0079300,0x10,mid-4,0,0,0,0,0,0});
                inputs = make(packet);
                return capture_resources(*engine,mappings,inputs,registry).missing;
            };
            check(tiled_array(3,false).empty());
            extent(image,49152);
            const auto split_wait = tiled_array(3,true);
            check(split_wait.size()==1 && split_wait[0].address==mid-4 && split_wait[0].bytes==8);
            const auto truncated = tiled_array(7,false);
            check(truncated.size()==1 && truncated[0].address==image && truncated[0].bytes==114688);
            for (auto format : {56u,22u}) {
                auto sample = [&](uint32_t address, uint32_t height, bool wait) {
                    auto packet = typed;
                    packet[3] = address >> 8;
                    packet[5] = ((height-1)<<14) | 63; // 256 pixels wide
                    packet[4] = 0xc0000000 | (format << 20);
                    packet[6] = format == 56 ? 0x90000f2e : 0x90000204;
                    if (wait) packet.insert(packet.end(),{0xc0079300,0x10,mid-4,0,0,0,0,0,0});
                    inputs = make(packet);
                    const auto out = capture_resources(*engine,mappings,inputs,registry);
                    check(out.overflow.empty());
                    return out.missing;
                };
                check(sample(image,64,false).empty());
                extent(image,65536);
                const auto missing = sample(image,64,true);
                check(missing.size() == 1 && missing[0].address == mid-4 && missing[0].bytes == 8);
                extent(image,65536);
                const auto it = std::ranges::find(inputs.resources,image,&gpu::Resource::address);
                check(it->bytes[32767] == 0x11 && it->bytes[32768] == 0x88);
                for (auto [address,height] : {std::pair{image+256,64u},std::pair{image,63u}}) {
                    check(mappings.covers_virtual(address,height*1024) && !mappings.owns_virtual(address,height*1024));
                    const auto rejected = sample(address,height,false);
                    check(rejected.size() == 1 && rejected[0].address == address && rejected[0].bytes == height*1024);
                    check(std::ranges::find(inputs.resources,address,&gpu::Resource::address) == inputs.resources.end());
                }
            }
        }
        // Direct R8_UNORM and R32_FLOAT use only the first eight pixel users.
        for (auto format : {1u,22u}) {
            auto packet = typed;
            packet[2] = 16u << 1;
            packet[4] = 0xc0000000 | (format<<20);
            packet[5] = 0x7fc07f;
            packet[6] = 0x90000204;
            auto observe = [&](const auto& commands) {
                inputs = make(commands);
                const auto out = capture_resources(*engine,mappings,inputs,registry);
                check(out.overflow.empty());
                return out.missing;
            };
            check(observe(packet).empty());
            extent(texture,512*512*(format == 1 ? 1 : 4));
            auto malformed = packet;
            malformed[9] = 1; // No metadata allowed.
            const auto rejected = observe(malformed);
            check(rejected.size() == 1 && rejected[0].address == texture && rejected[0].bytes == 4);
            auto ignored = [&](const auto& commands) {
                check(observe(commands).empty());
                check(std::ranges::find(inputs.resources,texture,&gpu::Resource::address) ==
                      inputs.resources.end());
            };
            auto shifted = packet;
            shifted[0] = 0xc00d7600;
            shifted.insert(shifted.begin()+3,4,0);
            ignored(shifted);
            packet[2] = 7u << 1;
            ignored(packet);
            packet.erase(packet.begin()+2);
            packet[0] = 0xc0087600;
            packet[1] = 0xc;
            ignored(packet);
        }
        typed[2] = 8; // Texture descriptor extends beyond the new pixel user count.
        auto short_bank = make(typed);
        capture_resources(*engine,mappings,short_bank,registry);
        check(std::ranges::find(short_bank.resources, texture, &gpu::Resource::address) ==
              short_bank.resources.end());
        words[3] = 0x100; // The entry address is unchanged but HI flags differ.
        auto stale = make(words);
        capture_resources(*engine, mappings, stale, registry);
        check(std::ranges::find(stale.resources, stream+32, &gpu::Resource::address) == stale.resources.end());
        // An earlier mismatched HI must not suppress a later valid binding
        // of the same entry within one submission.
        words.insert(words.end(), {0xc0017600,0xc9,0, 0xc0033500,3,0,3,0});
        auto rebound = make(words);
        capture_resources(*engine, mappings, rebound, registry);
        const auto recovered = std::ranges::find(rebound.resources, stream+32, &gpu::Resource::address);
        check(recovered != rebound.resources.end() && recovered->bytes == selected->bytes);
    }
    // One 64 KiB tile per uncompressed RGBA32_FLOAT plane. The texture
    // is read by the vertex stage and no compression metadata is live.
    {
        auto capture = [&](uint32_t attr, uint32_t mip) {
            auto frame = make({0xc0087600,0x8c,texture>>8,77u<<20,0,0x91b00fac,0,mip,0,0,
                               0xc0016900,0x318,target>>8,0xc0046900,0x31b,0,0x40738,0,attr,
                               0xc0016900,0x390,0,0xc0016900,0x3b0,0,0xc0016900,0x3b8,0x4dc6c000,
                               0xc0012d00,3,2});
            const auto ranges = capture_resources(*engine,mappings,frame,shaders);
            check(ranges.overflow.empty());
            if (attr == 0x48 && mip == 0x700000) {
                check(ranges.missing.empty() && frame.resources.size() == 2);
                for (auto address : {texture,target}) {
                    const auto it = std::ranges::find(frame.resources,address,&gpu::Resource::address);
                    check(it != frame.resources.end() && it->bytes.size() == 65536 &&
                          it->bytes[0] == (address == texture ? 61 : 62));
                }
            } else {
                check(frame.resources.size() == 1 && ranges.missing.size() == 1 &&
                      ranges.missing[0].address == (attr == 0x48 ? texture : target) &&
                      ranges.missing[0].bytes == 4);
            }
        };
        capture(0x48,0x700000);
        capture(0x180028,0x700000);
        capture(0x48,0x700080);
    }
    // Compute s[0:7] can sample the same uncompressed RGBA32_FLOAT tile.
    // A short user bank cannot complete a T# from stale upper registers.
    {
        auto capture = [&](uint32_t words, uint32_t mip) {
            auto frame = make({0xc0017600,0x213,words<<1,
                               0xc0087600,0x240,texture>>8,77u<<20,0,0x91b00fac,0,mip,0,0,
                               0xc0031500,1,1,1,0x41});
            const auto ranges = capture_resources(*engine,mappings,frame,shaders);
            check(ranges.overflow.empty());
            if (words < 8) {
                check(frame.resources.empty() && ranges.missing.empty());
            } else if (mip != 0x700000) {
                check(frame.resources.empty() && ranges.missing.size() == 1 &&
                      ranges.missing[0].address == texture && ranges.missing[0].bytes == 4);
            } else {
                check(ranges.missing.empty() && frame.resources.size() == 1);
                const auto& tile = frame.resources.front();
                check(tile.address == texture && tile.bytes.size() == 65536 && tile.bytes[0] == 61);
            }
        };
        capture(14,0x700000);
        capture(7,0x700000);
        capture(14,0x700080);
    }
    // Keep both metadata planes separate from the corresponding color.
    {
        constexpr uint32_t source_keys = base + 0x50000, target_keys = base + 0x60000;
        write(source_keys, uint32_t(0x40404040));
        write(target_keys, uint32_t(0xffffffff));
        auto capture = make({0xc0087600,0xc,texture>>8,50u<<20,0,0x91b00fac,0,0x700000,
                             0x6b0000,source_keys>>16, 0xc0016900,0x318,target>>8,
                             0xc0046900,0x31b,0,0x10008024,0,0x180028,
                             0xc0016900,0x325,target_keys>>8,0xc0016900,0x390,0,
                             0xc0016900,0x3a8,0,0xc0016900,0x3b0,0,0xc0016900,0x3b8,0x4dc6c000,
                             0xc0012d00,3,2});
        const auto ranges = capture_resources(*engine, mappings, capture, shaders);
        check(ranges.missing.empty() && ranges.overflow.empty() && capture.resources.size() == 4);
        auto plane = [&](uint32_t address, size_t size, uint8_t first) {
            const auto it = std::ranges::find(capture.resources, address, &gpu::Resource::address);
            check(it != capture.resources.end() && it->bytes.size() == size && it->bytes[0] == first);
        };
        plane(texture,65536,61);
        plane(target,65536,62);
        plane(source_keys,4096,0x40);
        plane(target_keys,4096,0xff);
        {
            auto volume = make({0xc0087600,0xc,texture>>8,71u<<20,0,0xa1b00fac,1,0x700000,
                                0x6b0000,source_keys>>16, 0xc0016900,0x318,(large+0x40000)>>8,
                                0xc0046900,0x31b,2u<<13,0x10040730,0,0x180028,
                                0xc0016900,0x325,target_keys>>8,0xc0016900,0x390,0,
                                0xc0016900,0x3a8,0,0xc0016900,0x3b0,0,0xc0016900,0x3b8,0x4ec6c001,
                                0xc0012d00,3,2});
            const auto out = capture_resources(*engine,mappings,volume,shaders);
            check(out.missing.empty() && out.overflow.empty() && volume.resources.size() == 4);
            for (auto [at,size] : std::array<std::pair<uint32_t,size_t>,4>{{
                     {texture,131072},{large+0x40000,131072},{source_keys,512},{target_keys,512}}}) {
                auto it = std::ranges::find(volume.resources,at,&gpu::Resource::address);
                check(it != volume.resources.end() && it->bytes.size() == size);
            }
            auto partial = make({0xc0047600,0xc,texture>>8,71u<<20,0,0xa1b00fac,
                                 0xc0012d00,3,2});
            auto absent = capture_resources(*engine,mappings,partial,shaders);
            check(absent.missing.size() == 1 && absent.missing.front().address == texture);
            volume.resources.clear();
            auto& words = volume.commands.words;
            *std::ranges::find(words,0x390u) = 0x391; // missing high word for slot zero
            absent = capture_resources(*engine,mappings,volume,shaders);
            check(absent.missing.size() == 1 && absent.missing.front().address == large+0x40000);

        }

        {
            constexpr uint32_t in = base+(1u<<20), out = base+(4u<<20);
            auto volume = make({0xc0087600,0xc,in>>8,0xc3200000,0x7c007,0xa1b00fac,31,0x700000,
                                0x6b0000,source_keys>>16, 0xc0016900,0x318,out>>8,
                                0xc0046900,0x31b,32u<<13,0x10008024,0,0x180028,
                                0xc0016900,0x325,target_keys>>8,0xc0016900,0x390,0,
                                0xc0016900,0x3a8,0,0xc0016900,0x3b0,0x7c01f,0xc0016900,0x3b8,0x4ec6c01f,
                                0xc0012d00,3,2});
            const auto result = capture_resources(*engine,mappings,volume,shaders);
            // The two full volumes plus keys exceed the base PS5S limit.
            check(result.missing.empty() && result.overflow.size()==1 && volume.resources.size()==3);
            check(result.overflow[0].address==out && result.overflow[0].bytes.size()==32*65536);
            for (auto [at,size] : std::array<std::pair<uint32_t,size_t>,3>{{
                     {in,32*65536},{source_keys,8192},{target_keys,8192}}}) {
                auto it = std::ranges::find(volume.resources,at,&gpu::Resource::address);
                check(it != volume.resources.end() && it->bytes.size()==size);
            }
            auto partial = make({0xc0047600,0xc,in>>8,0xc3200000,0x7c007,0xa1b00fac,
                                 0xc0012d00,3,2});
            auto absent = capture_resources(*engine,mappings,partial,shaders);
            check(absent.missing.size()==1 && absent.missing.front().address==in);
        }

        // The tiled extent can cross a remap boundary. A gap or a
        // non-visible mapping still fails the whole observation.
        constexpr uint32_t split = base + (8u << 20);
        auto map_half = [&](uint32_t offset) {
            write(slot, uint64_t(split + offset));
            check(!mappings.map(*engine, {.rdi=slot, .rsi=32768, .rdx=0x32, .rcx=0x10,
                .r8=(16u << 20)+offset}, all, all));
        };
        map_half(0);
        constexpr uint32_t list = split + 32768 - 8;
        constexpr std::array<uint32_t,4> pairs{0x30,0x11223344,0x31,0x55667788};
        write(list,std::array{pairs[0],pairs[1]});
        auto split_tables = [&](bool mapped) {
            for (auto packet : {0xc0039f00u,0xc0036300u,0xc0036400u}) {
                auto registers = make({packet,list,0,0x80000000,2});
                auto draw = registers;
                draw.commands.words.insert(draw.commands.words.end(),{0xc0033500,3,0,3,0});
                const auto original = draw;
                const auto result = capture_resources(*engine,mappings,registers,shaders);
                check(result.overflow.empty());
                ScopedResourceRegisters expected;
                auto& bank = packet == 0xc0039f00 ? expected.cx :
                             packet == 0xc0036300 ? expected.sh : expected.uc;
                bank = {{pairs[0],pairs[1]},{pairs[2],pairs[3]}};
                ScopedResourceState state;
                size_t visits = 0;
                auto observe = [&] {
                    resource_detail::Snapshotter(*engine,mappings,draw,shaders,state,nullptr)
                        .observe_registers([&](size_t offset, const auto& paths, const auto& local) {
                            ++visits;
                            check(offset == 5 && paths.size() == 1 && paths.front() == expected && local == expected);
                        });
                };
                if (!mapped) {
                    check(result.missing.size() == 1 && result.missing.front().address == list &&
                          result.missing.front().bytes == sizeof(pairs) && registers.resources.empty());
                    try { observe(); check(false); }
                    catch (const gpu::Error& e) { check(std::string_view(e.reason) == "incomplete_history_table"); }
                    check(!visits && state.paths == ScopedResourceState{}.paths);
                } else {
                    check(result.missing.empty() && registers.resources.size() == 1);
                    const auto& resource = registers.resources.front();
                    check(resource.address == list && resource.bytes.size() == sizeof(pairs) &&
                          !std::memcmp(resource.bytes.data(),pairs.data(),sizeof(pairs)));
                    observe();
                    check(visits == 1 && state.paths.size() == 1 && state.paths.front() == expected);
                }
                check(draw == original);
                std::array<uint8_t,sizeof(pairs)> live{};
                const size_t available = mapped ? sizeof(pairs) : 8;
                engine->read(list,std::span(live).first(available));
                check(!std::memcmp(live.data(),pairs.data(),available));
            }
        };
        split_tables(false);
        capture.commands.words[2] = split >> 8;
        capture.resources.clear();
        auto incomplete = capture_resources(*engine, mappings, capture, shaders);
        check(incomplete.missing.size() == 1 && incomplete.missing.front().address == split);
        auto volume = make({0xc0087602,0x240,split>>8,11u<<20,0,0xa0900004,
                            31,0x700000,0,0,0xc0031502,1,1,1,1});
        auto gap = capture_resources(*engine,mappings,volume,shaders);
        check(gap.missing.size() == 1 && gap.missing.front().bytes == 65536 && volume.resources.empty());
        map_half(32768);
        check(!mappings.owns_virtual(split,65536) && mappings.covers_virtual(split,65536));
        write(list+8,std::array{pairs[2],pairs[3]});
        split_tables(true);
        // Only the register table may span mappings. An identical WRITE_DATA
        // range and a nested wait must still require single-mapping ownership.
        for (bool first : {false,true}) {
            auto mixed = make({0xc0039f00,list,0,0x80000000,2});
            auto& words = mixed.commands.words;
            words.insert(first ? words.begin() : words.end(),{0xc0063700,0x500,list,0,1,2,3,4});
            words.insert(words.end(),{0xc0079300,0x10,list+4,0,0,0,0,0,0});
            const auto observed = capture_resources(*engine,mappings,mixed,shaders);
            check(observed.missing.size() == 2 && observed.missing[0].address == list &&
                  observed.missing[0].bytes == 16 && observed.missing[1].address == list+4 &&
                  observed.missing[1].bytes == 8);
            check(mixed.resources.size() == 1 && mixed.resources.front().address == list &&
                  mixed.resources.front().bytes.size() == sizeof(pairs) &&
                  !std::memcmp(mixed.resources.front().bytes.data(),pairs.data(),sizeof(pairs)));
        }
        write(split+32768, uint32_t(0x12345678));
        check(capture_resources(*engine,mappings,volume,shaders).missing.empty());
        check(volume.resources.size() == 1 && volume.resources.front().bytes.size() == 65536 &&
              volume.resources.front().bytes[32768] == 0x78);
        capture.resources.clear();
        auto complete = capture_resources(*engine, mappings, capture, shaders);
        check(complete.missing.empty());
        plane(split,65536,0);
        check(std::ranges::find(capture.resources,split,&gpu::Resource::address)->bytes[32768] == 0x78);
        write(slot, uint64_t(base));
    }
    // A compute store and a later draw can describe the same linear image.
    // Snapshot the shared allocation once and leave its guest bytes intact.
    {
        auto capture = make({0xc0087600,0x240,target>>8,0xc3800000,0x1fc01f,0xd0000f2e,0,0x700000,0,0,
                             0xc0031500,16,16,1,0x41,
                             0xc0016900,0x318,target>>8,0xc0046900,0x31b,0,0x8828,0,0x48,
                             0xc0016900,0x390,0,0xc0016900,0x3b0,0x1fc07f,0xc0016900,0x3b8,0x4dc00000,
                             0xc0012d00,3,2});
        const auto ranges = capture_resources(*engine, mappings, capture, shaders);
        check(ranges.missing.empty() && ranges.overflow.empty() && capture.resources.size() == 1);
        const auto& image = capture.resources.front();
        check(image.address == target && image.bytes.size() == 65536 && image.bytes.front() == 62);
    }
    {
        // A mip-zero render view still aliases the full compute mip chain.
        auto capture = make({0xc0016900,0x318,large>>8, 0xc0016900,0x390,0,
                             0xc0046900,0x31b,0,0x10040718,0,0x180028,
                             0xc0016900,0x325,target>>8, 0xc0016900,0x3a8,0,
                             0xc0016900,0x3b0,0x803fc0ff, 0xc0016900,0x3b8,0x4dc6c000,
                             0xc0012d00,3,2});
        const auto ranges = capture_resources(*engine,mappings,capture,shaders);
        check(ranges.missing.empty() && ranges.overflow.empty() && capture.resources.size()==2);
        auto plane = [&](uint64_t address, size_t bytes, uint8_t first) {
            const auto it = std::ranges::find(capture.resources,address,&gpu::Resource::address);
            check(it!=capture.resources.end() && it->bytes.size()==bytes && it->bytes.front()==first);
        };
        plane(large,6*65536,63);
        plane(target,1536,62);
        // Same channel layout but no extra mips. The key page must
        // follow DccKeyCount, with no offset into a shared tail.
        capture.resources.clear();
        *std::ranges::find(capture.commands.words,0x803fc0ffu) = (239u<<14)|134u;
        const auto single = capture_resources(*engine,mappings,capture,shaders);
        check(single.missing.empty() && single.overflow.empty() && capture.resources.size()==2);
        plane(large,4*65536,63);
        plane(target,4096,62);
    }
    // A banked GE_INDEX_TYPE controls both offset and byte extent.
    for (auto [type, width] : std::array<std::pair<uint32_t, uint32_t>, 3>{{{0, 2}, {1, 4}, {2, 1}}}) {
        auto draw = make({0xc0012600, indices, 0, 0xc0017a00, 0x20000243, 0x400 | type,
                          0xc0033500, 6, 1, 6, 0});
        auto proof = capture_resources(*engine, mappings, draw, shaders);
        check(proof.missing.empty() && draw.resources.size() == 1);
        check(draw.resources[0].address == indices + width && draw.resources[0].bytes.size() == 6 * width);
    }
    for (uint32_t selector : {0x10000243u, 0x30000243u, 0x10000242u}) {
        auto draw = make({0xc0012600, indices, 0, 0xc0017a00, selector, 1,
                          0xc0033500, 6, 0, 6, 0});
        auto proof = capture_resources(*engine, mappings, draw, shaders);
        check(proof.missing.size() == 1 && proof.missing[0].address == indices && draw.resources.empty());
    }
    auto first = make({0xc0036300, table, 0, 0x80000000, 4,
                       0xc0087600, 0x0c, texture >> 8, 56u << 20, 0, 0x91b00fac, 0, 0x700000, 0, 0,
                       0xc0016900, 0x318, target >> 8,
                       0xc0016900, 0x390, 0,
                       0xc0016900, 0x3b0, 0,
                       0xc0016900, 0x3b8, 0x4dc6c000,
                       0xc0016900, 0x31c, 0x8028,
                       0xc0002a00, 0, 0xc0012600, indices, 0});
    ScopedResourceState state;
    auto setup = capture_resources(*engine, mappings, first, shaders, &state);
    check(setup.missing.empty() && setup.overflow.empty());
    check(first.resources.size() == 1 && first.resources[0].address == table);
    auto second = make({0xc0033500, 4, 0, 3, 0, 0xc0012d00, 3, 2,
                        0xc0064900, 0x528, 0x40000000, label, 0, 1, 0, 0,
                        0xc0053c00, 0x13, label, 0, 1, UINT32_MAX, 0x19,
                        0xc0055000, 0, large, 0, 0x50000000, 0, 5<<20});
    auto saved = capture_resources(*engine, mappings, second, shaders, &state);
    check(gpu::decode_submission(gpu::encode_submission(second)) == second);
    auto verify = [&](uint64_t address, size_t bytes, uint8_t value) {
        auto it = std::ranges::find(second.resources, address, &gpu::Resource::address);
        check(it != second.resources.end() && it->bytes.size() == bytes && it->bytes[0] == value);
    };
    {
        auto primitive = blob;
        primitive[22] = 2u << 16;
        primitive[24] = 0xc8;
        primitive[26] = 0xc9;
        write(header + 256, primitive);
        write(code + 256, uint32_t(0xbf810000));
        check(!shaders.create(engine->memory(), slot+16, header+256, code+256, [](auto...) { return true; }));
        constexpr uint32_t uniform = base + 0x400000, meta = uniform + 128, stream = uniform + 256;
        write(meta, std::array<uint32_t,4>{77*128+96, (16<<14)+64*128+32,
                                       (24<<14)+64*128+32, (32<<14)+56*128+96});
        write(meta+16, std::array<uint32_t,4>{stream, 40<<16, 4, 0x5204});
        write(meta+32, std::array<uint32_t,3>{0,1,2});
        write(stream+40, uint32_t(32));
        auto indexed = make({0xc0027600, 0xc8, (code+256)>>8, 0,
                             0xc0097600, 0x8b, 0x30010, uniform, 0x100000, 4, 0x4dfac, meta+16, 0, meta, 0,
                             0xc0017a00, 0x10000242, 4, 0xc0017900, 0x24a, 1,
                             0xc0012600, meta+32, 0, 0xc0017a00, 0x20000243, 0x401,
                             0xc0033500, 3, 0, 3, 0});
        auto proof = capture_resources(*engine, mappings, indexed, shaders);
        check(proof.missing.empty() && proof.overflow.empty());
        std::swap(indexed, second);
        verify(stream+40, 120, 32);
        verify(meta, 16, uint8_t(77*128+96));
        verify(meta+16, 16, uint8_t(stream));
        std::swap(indexed, second);
        {
            constexpr auto data = uniform+8192;
            write(data, std::array<uint32_t,6>{1,2,3,4,5,6});
            auto typed = [&](uint32_t count, uint32_t stride) {
                auto input = make({0xc0027600,0xc8,(code+256)>>8,0,
                               0xc0057600,0x8b,count<<1,data,stride<<16,3,0x4022c,
                               0xc0012600,meta+32,0, 0xc0002a00,1, 0xc0033500,3,0,3,0});
                const auto ranges = capture_resources(*engine,mappings,input,shaders);
                check(ranges.missing.empty() && ranges.overflow.empty());
                const auto it = std::ranges::find(input.resources,data,&gpu::Resource::address);
                if (it == input.resources.end()) return false;
                check(it->bytes.size() == 24 && it->bytes.front() == 1 && it->bytes[20] == 6);
                return true;
            };
            check(typed(4,8));
            check(!typed(3,8) && !typed(4,4));
        }
        {
            // A previous program left a typed descriptor beyond the current
            // eight user words. Neither half is an independent pointer.
            auto prefix = indexed.commands.words;
            prefix.insert(prefix.begin(), {0xc0047600, 0x94, target, 4u << 16, 8, 0x39fac});
            auto residual = make(prefix);
            const auto extra = capture_resources(*engine, mappings, residual, shaders);
            check(extra.missing.empty() && residual.resources == indexed.resources);
            // A predicated call may replace the VS with a program that
            // declares no user data. The observer still explores both paths.
            constexpr auto child = base + 0x600000;
            const std::array<uint32_t,6> body{0xc0017600,0x8b,0x30000, 0xc0012d00,3,2};
            write(child,body);
            auto both = prefix;
            both.insert(both.end(), {0xc0023f01, child, 0, 0x0f200006});
            auto fork = make(both);
            const auto branches = capture_resources(*engine, mappings, fork, shaders);
            check(branches.missing.empty() && fork.resources.size() == indexed.resources.size()+1);
            // With twelve live users, a direct float4 V# in words 8..11
            // consumes both of the legacy pointer slots. Keep the actual
            // records and never chase the packed stride/control as addresses.
            auto direct = prefix;
            direct[12] = 0x30018;
            direct[3] = 16u << 16;
            direct[4] = 3;
            direct[5] = 0x4dfac;
            auto typed = make(direct);
            const auto gathered = capture_resources(*engine, mappings, typed, shaders);
            check(gathered.missing.empty() && gathered.overflow.empty());
            const auto buffer = std::ranges::find(typed.resources, target, &gpu::Resource::address);
            check(buffer != typed.resources.end() && buffer->bytes.size() == 48 && buffer->bytes[0] == 62);
            direct[3] |= 0x10; // Unmapped 48-bit V# base with nonzero high address bits.
            auto absent = make(direct);
            const auto unresolved = capture_resources(*engine, mappings, absent, shaders);
            check(unresolved.missing.size() == 1 && unresolved.missing.front().address == (uint64_t{0x10} << 32 | target) &&
                  unresolved.missing.front().bytes == 48);
            // The same positions really are pointer pairs when declared.
            prefix[2] = vdesc;
            prefix[3] = 0;
            prefix[4] = label;
            prefix[5] = 0;
            prefix[12] = 0x30018;
            auto pointers = make(prefix);
            const auto live = capture_resources(*engine, mappings, pointers, shaders);
            check(live.missing.empty());
            for (auto address : {vdesc, label})
                check(std::ranges::find(pointers.resources, address, &gpu::Resource::address) != pointers.resources.end());
        }
        // A later stale HI cannot borrow the legacy binding to fetch vertex
        // zero. Its inclusion would extend the original interval backwards.
        auto commands = indexed.commands.words;
        commands.insert(commands.end(), {0xc0017600,0xc9,0x100, 0xc0017900,0x24a,0,
                                         0xc0033500,3,0,3,0});
        auto stale = make(std::move(commands));
        capture_resources(*engine, mappings, stale, shaders);
        check(stale.resources == indexed.resources);
    }
    verify(indices, 6, 99);
    verify(label, 8, 77);
    verify(code, 16, 0);
    verify(header, sizeof(blob), 0x31);
    verify(vdesc, 32, uint8_t(vertices));
    verify(vertices, 128, 87);
    verify(texture, 65536, 61);
    verify(target, 65536, 62);
    check(saved.missing.size() == 1 && saved.missing[0].address == 0x50000000);
    check(saved.overflow.size() == 1 && saved.overflow[0].address == large &&
          saved.overflow[0].bytes.size() == (5<<20) && saved.overflow[0].bytes[0] == 63);
    second = make({0xc0087600, 0x4c, vertices, 32<<16, 4, 0x4dfac, vertices+16, 32<<16, 4, 0x38fac,
                   0xc0087600, 0x0c, texture >> 8, 56u << 20, 1u<<31, 0x90000fac, 63, 0, 0, 0,
                   0xc0016900, 0x318, target >> 8, 0xc0016900, 0x390, 0,
                   0xc0016900, 0x3b0, 63 << 14, 0xc0016900, 0x3b8, 0x09000000,
                   0xc0016900, 0x31c, 0x8028, 0xc0012d00, 3, 2});
    auto linear = capture_resources(*engine, mappings, second, shaders);
    check(linear.missing.empty() && linear.overflow.empty());
    verify(vertices, 96, 87);
    verify(texture, 256, 61);
    verify(target, 256, 62);
    for (uint32_t extent : {0u, 8u}) {
        second = make({0xc0087600, 0x0c, texture >> 8, 56u << 20, (extent << 14) | (extent >> 2),
                       0x90100fac, 0, 0x700000, 0, 0, 0xc0012d00, 3, 2});
        check(capture_resources(*engine, mappings, second, shaders).missing.empty());
        verify(texture, extent ? 1024 : 256, 61);
    }
    second = make({0xc0087600, 0x0c, texture >> 8, 56u << 20, 0,
                   0x90100fac, 1, 0x700000, 0, 0, 0xc0012d00, 3, 2});
    check(capture_resources(*engine, mappings, second, shaders).missing.size() == 1);
    // Both graphics banks can hold standard one- and two-byte array views. Include
    // the padded slice extent and reject a mismatched channel selector.
    for (uint32_t bank : {0x0cu,0x8cu}) {
        auto array = [&](uint32_t format, uint32_t control, uint32_t layers) {
            second = make({0xc0087600,bank,texture>>8,0xc0000000u|(format<<20),0xfc00f,
                           control,layers-1,0x700000,0,0,0xc0012d00,3,2});
            return capture_resources(*engine,mappings,second,shaders);
        };
        check(array(1,0xd0500204,225).missing.empty());
        verify(texture,921600,61);
        check(array(1,0xd0900204,2).missing.empty());
        verify(texture,131072,61);
        check(array(1,0xd090022c,2).missing.size() == 1 && second.resources.empty());
        check(array(7,0xd0500204,4).missing.empty());
        verify(texture,32768,61);
        check(array(14,0xd090022c,2).missing.empty());
        verify(texture,131072,61);
        auto bad = array(7,0xd050022c,4);
        check(bad.missing.size()==1 && bad.missing[0].address==texture && second.resources.empty());
    }
    // A predicated IB may be skipped. Capture resources in both cases
    // without using the pre-submit value of the GPU predicate to decide.
    constexpr auto ib = base + 1024;
    const std::array<uint32_t, 15> nested{
        0xc0087602, 0x240, vertices, 4<<16, 3, 0x14204, indices, 1<<16, 3, 0x5004,
        0xc0031502, 1, 1, 1, 1};
    write(ib, nested);
    second = make({0xc0022000, 0x31100, label, 0, 0xc0023f01, ib, 0, 0x0f20000f,
                   0xc0022000, 0x1100, 0, 0});
    ScopedResourceState branch;
    auto conditional = capture_resources(*engine, mappings, second, shaders, &branch);
    check(branch.paths.size() == 2 && branch.paths.front().sh.empty());
    check(conditional.missing.empty() && second.resources.size() == 4);
    verify(ib, sizeof(nested), 2);
    verify(label, 8, 77);
    verify(vertices, 12, 87);
    verify(indices, 3, 99);
    // A child can set a binding consumed only outside the IB. Exercise
    // both a same-submit dispatch and an inherited one on the next submit.
    auto conditional_setter = [&](uint32_t source) {
        // Push and restore CX around an SH update. SH persists after pop.
        write(ib, std::array<uint32_t, 14>{0xc0031068, 3, 0, 0, 0,
              0xc0047600, 0x240, source, 1<<16, 3, 0x5004, 0xc0011068, 2, 0});
        return make({0xc0047600, 0x240, vertices, 1<<16, 4, 0x5004,
                     0xc0022000, 0x31100, label, 0, 0xc0023f01, ib, 0, 0x0f20000e,
                     0xc0022000, 0x1100, 0, 0, 0xc0031500, 1, 1, 1, 0x41});
    };
    for (uint64_t value : {0, 1}) {
        write(label, value);
        ScopedResourceState alternatives;
        second = conditional_setter(indices);
        auto both = capture_resources(*engine, mappings, second, shaders, &alternatives);
        check(alternatives.paths.size() == 2 && both.missing.empty() && second.resources.size() == 4);
        verify(label, 8, value);
        verify(ib, 56, 0x68);
        verify(vertices, 4, 87);
        verify(indices, 3, 99);
        second = make({0xc0031500, 1, 1, 1, 0x41});
        auto inherited = capture_resources(*engine, mappings, second, shaders, &alternatives);
        check(inherited.missing.empty() && second.resources.size() == 2);
        verify(vertices, 4, 87);
        verify(indices, 3, 99);
        second = make({0xc0047600, 0x240, target, 1<<16, 2, 0x5004, 0xc0031500, 1, 1, 1, 0x41});
        auto common = capture_resources(*engine, mappings, second, shaders, &alternatives);
        check(alternatives.paths.size() == 1 && common.missing.empty() && second.resources.size() == 1);
        verify(target, 2, 62);
    }
    write(label, uint64_t(77));
    second = conditional_setter(0x50000000);
    auto missing = capture_resources(*engine, mappings, second, shaders);
    check(missing.missing.size() == 1 && missing.missing[0].address == 0x50000000 &&
          missing.missing[0].bytes == 3);
    verify(vertices, 4, 87);

    // Independent conditional writes double the set of possible states.
    // Reject an unbounded union without mutating the last committed state.
    ScopedResourceState bounded;
    for (unsigned bit = 0; bit < 4; ++bit) {
        write(ib, std::array<uint32_t, 3>{0xc0017600, 0x240 + bit, bit + 1});
        second = make({0xc0022000, 0x31100, label, 0, 0xc0023f01, ib, 0, 0x0f200003,
                       0xc0022000, 0x1100, 0, 0});
        auto previous = bounded.paths;
        try {
            capture_resources(*engine, mappings, second, shaders, &bounded);
            check(bit < 3 && bounded.paths.size() == (2u << bit));
        } catch (const gpu::Error& e) {
            check(bit == 3 && std::string_view(e.reason) == "capture_predication_limit" &&
                  bounded.paths == previous && second.resources.empty());
        }
    }
    write(ib, std::array<uint32_t, 4>{0xc0023f00, ib, 0, 4});
    second = make({0xc0023f00, ib, 0, 4});
    auto loop = capture_resources(*engine, mappings, second, shaders);
    check(loop.missing.size() == 1 && loop.missing[0].address == ib);
    verify(ib, 16, 0);

    auto storage = [&](uint32_t format, uint32_t control, uint32_t depth, size_t expected) {
        second = make({0xc0087602, 0x240, texture >> 8, format<<20, 0, control,
                       depth-1, 0x700000, 0, 0, 0xc0031502, 1, 1, 1, 1});
        auto result = capture_resources(*engine, mappings, second, shaders);
        check(result.missing.empty() && result.overflow.empty());
        verify(texture, expected, 61);
    };
    storage(56, 0xd1b00f2e, 1, 65536);
    storage(20, 0xd1b00204, 1, 65536);
    storage(5, 0xd1800204, 1, 65536);
    storage(22, 0xd1800204, 2, 131072);
    storage(11, 0xa0900004, 32, 65536);
    storage(11, 0xa0900004, 33, 131072);
    storage(13, 0xa0900204, 33, 131072);
    storage(13, 0xa1b00204, 33, 33*65536);
    storage(181, 0xd0900fac, 2, 131072);
    storage(60, 0xa1b00fac, 2, 131072);
    storage(60, 0xa0000fac, 16, 4096);

    // A shorter RSRC2 declaration leaves the trailing V# words in SH
    // registers. Only complete descriptors inside the new count are live.
    {
        constexpr uint32_t stale = 0x50000000;
        ScopedResourceState bank;
        auto bindings = make({0xc0107602,0x240,texture,4u<<16,3,0x5204,
                              target,16u<<16,3,0x5204, large,256u<<16,3,0x14204,
                              stale,4u<<16,5,0x5204});
        const auto initial = capture_resources(*engine,mappings,bindings,shaders,&bank);
        check(initial.missing.empty() && initial.overflow.empty() && bindings.resources.empty());
        for (auto count : {16u,15u,12u,11u,8u,7u,4u,3u}) {
            second = make({0xc0017602,0x213,count<<1, 0xc0031502,1,1,1,0x41});
            const auto ranges = capture_resources(*engine,mappings,second,shaders,&bank);
            check(ranges.overflow.empty() && second.resources.size() == std::min(3u,count/4));
            if (count >= 4) verify(texture,12,61);
            if (count >= 8) verify(target,48,62);
            if (count >= 12) verify(large,768,63);
            if (count == 16)
                check(ranges.missing.size() == 1 && ranges.missing[0].address == stale &&
                      ranges.missing[0].bytes == 20);
            else check(ranges.missing.empty());
        }
    }

    for (uint32_t format : {0xb004u, 0xb204u}) {
        for (uint32_t stride : {2u,4u}) {
            second = make({0xc0017602,0x213,8, 0xc0047602,0x240,texture,stride<<16,5,format,
                           0xc0031502,1,1,1,0x41});
            const auto result = capture_resources(*engine,mappings,second,shaders);
            check(result.missing.empty() && result.overflow.empty());
            if (stride == 2) verify(texture,10,61);
            else check(second.resources.empty());
        }
    }

    // Observe each T# independently so a matching render target cannot
    // conceal a missing image dependency. The linear rows are unpadded.
    {
        constexpr uint32_t unmapped = 0x50000000;
        auto image = [&](uint32_t address, uint32_t format, uint32_t control,
                         uint32_t width, uint32_t height) {
            return make({0xc0087602, 0x240, address >> 8, (format << 20) | ((width-1) << 30),
                         ((height-1) << 14) | ((width-1) >> 2), control, 0, 0x700000, 0, 0,
                         0xc0031502, 1, 1, 1, 1});
        };
        auto snapshot = [&](gpu::SubmissionCapture capture, uint32_t address, size_t bytes, uint8_t value) {
            second = std::move(capture);
            const auto result = capture_resources(*engine, mappings, second, shaders);
            check(result.missing.empty() && result.overflow.empty() && second.resources.size() == 1);
            verify(address, bytes, value);
        };
        auto absent = [&](gpu::SubmissionCapture capture, uint32_t address, size_t bytes) {
            const auto result = capture_resources(*engine, mappings, capture, shaders);
            check(result.missing.size() == 1 && result.missing.front().address == address &&
                  result.missing.front().bytes == bytes && result.overflow.empty() && capture.resources.empty());
        };
        snapshot(image(texture,29,0xd000022c,64,3),texture,768,61);
        snapshot(image(texture,22,0xd0000204,128,3),texture,1536,61);
        snapshot(image(texture,27,0x9000022c,128,128),texture,65536,61);
        // Compute user 0 holds a linear R8_UINT T#. Its active row must
        // already align to 256 bytes, without adding pitch padding.
        auto r8 = [&](uint32_t width) {
            auto capture = image(texture,5,0x90000204,width,3);
            auto& words = capture.commands.words;
            words.insert(words.begin()+10,{0xc0017602,0x213,8u<<1});
            return capture;
        };
        snapshot(r8(256),texture,768,61);
        snapshot(r8(512),texture,1536,61);
        auto undeclared = image(texture,5,0x90000204,256,3);
        const auto ignored = capture_resources(*engine,mappings,undeclared,shaders);
        check(ignored.missing.empty() && ignored.overflow.empty() && undeclared.resources.empty());
        absent(r8(64),texture,4);
        auto packed = r8(256);
        packed.commands.words[8] = 1u<<21;
        absent(std::move(packed),texture,4);
        // A four-word user bank cannot complete a T# from a stale tail.
        auto short_bank = image(unmapped,27,0x9000022c,128,128);
        auto& words = short_bank.commands.words;
        words.insert(words.begin()+10, {0xc0017602,0x213,4u<<1});
        auto observed = capture_resources(*engine, mappings, short_bank, shaders);
        check(observed.missing.empty() && observed.overflow.empty() && short_bank.resources.empty());
        words[12] = 8u<<1;
        absent(std::move(short_bank),unmapped,65536);
        snapshot(image(texture,50,0xd0100fac,3,3),texture,256,61);
        snapshot(image(texture,50,0xd0100fac,9,3),texture,512,61);
        absent(image(texture,22,0xd000022c,64,3),texture,4);
        absent(image(texture,29,0xd0000204,64,3),texture,4);
        absent(image(texture,29,0x9000022c,128,128),texture,4);
        absent(image(texture,27,0xd0100fac,3,3),texture,4);
        absent(image(texture,29,0xd000022c,63,3),texture,4);
        auto metadata = image(texture,50,0xd0100fac,3,3);
        metadata.commands.words[8] = 1;
        absent(std::move(metadata),texture,4);
        absent(image(unmapped,27,0x9000022c,128,128),unmapped,65536);
        absent(image(unmapped,50,0xd0100fac,3,3),unmapped,256);

        // CX dimensions pack width above height, unlike the T#.
        auto linear_target = [&](uint32_t address, uint32_t info, uint32_t width,
                                 uint32_t height, uint32_t attr = 0x48) {
            return make({0xc0016900,0x318,address>>8, 0xc0046900,0x31b,0,info,0,attr,
                         0xc0016900,0x390,0, 0xc0016900,0x3b0,((width-1)<<14)|(height-1),
                         0xc0016900,0x3b8,0x4dc00000, 0xc0012d00,3,2});
        };
        snapshot(linear_target(target,0x40714,64,3),target,768,62);
        absent(linear_target(target,0x40714,64,3,0x49),target,4);
        absent(linear_target(unmapped,0x40714,64,3),unmapped,768);
        snapshot(linear_target(target,0x8004,512,512),target,512*512,62);
        snapshot(linear_target(target,0x8004,256,3),target,768,62);
        absent(linear_target(target,0x8004,128,3),target,4);
        absent(linear_target(target,0x8004,256,3,0x49),target,4);
        absent(linear_target(unmapped,0x8004,512,512),unmapped,512*512);
    }

    // Indexed image stores read a single float4. The output is checked
    // by the write journal and must not consume the PS5S input budget.
    auto store = [&](uint32_t input) {
        return make({0xc00c7600, 0x240, large >> 8, 0xc3800000, 0xffc0ff, 0xd1b00f2e,
                     0, 0x700000, 0, 0, input, 16u << 16, 1, 0x4dfac,
                     0xc0031500, 128, 128, 1, 0x41});
    };
    for (const auto input : {label, large, 0x50000000u}) {
        second = store(input);
        ScopedResourceState fresh;
        auto reads = resource_detail::Snapshotter(*engine, mappings, second, shaders, fresh, nullptr)
                         .indexed_dependencies();
        check(reads.overflow.empty());
        if (input == 0x50000000u) {
            check(reads.missing.size() == 1 && reads.missing[0].address == input &&
                  reads.missing[0].bytes == 16 && second.resources.empty());
        } else {
            check(reads.missing.empty() && second.resources.size() == 1);
            verify(input, 16, input == label ? 77 : 63);
        }
    }

    gpu::OfflineDisplay display{1, 64, 64, {texture, target}};
    second = make({0xc004105c, 1, 1, 1, 0, 0});
    auto selected = capture_resources(*engine, mappings, second, shaders, nullptr, &display);
    check(selected.missing.empty() && second.resources.size() == 1);
    verify(target, 65536, 62);
    second = make({0xc004105c, 1, UINT32_MAX, 1, 0, 0});
    auto blank = capture_resources(*engine, mappings, second, shaders, nullptr, &display);
    check(blank.missing.empty() && blank.overflow.empty() && second.resources.empty());
    display.addresses[1] = 0x50000000;
    second = make({0xc004105c, 1, 1, 1, 0, 0});
    auto unmapped = capture_resources(*engine, mappings, second, shaders, nullptr, &display);
    check(unmapped.missing.size() == 1 && unmapped.missing[0].address == display.addresses[1] &&
          second.resources.empty());
    // Metadata passes still reference backing stores even without a PS.
    constexpr uint32_t cmask = large + 65536, htile = cmask + 65536;
    write(cmask, uint32_t(107));
    write(htile, uint32_t(108));
    second = make({0xc0016900, 2, 0, 0xc0016900, 5, htile >> 8, 0xc0016900, 7, 0,
                   0xc0066900, 0x10, 0x20000183, 1, texture >> 8, target >> 8,
                   texture >> 8, target >> 8, 0xc0056900, 0x1a, 0, 0, 0, 0, 0,
                   0xc0012d00, 3, 2});
    auto depth = capture_resources(*engine, mappings, second, shaders);
    check(depth.missing.empty() && second.resources.size() == 3);
    verify(texture, 65536, 61);
    verify(target, 65536, 62);
    verify(htile, 32768, 108);
    second = make({0xc0016900, 0x318, large >> 8, 0xc0056900, 0x31b, 0, 0xa828, 0, 0x48,
                   cmask >> 8, 0xc0016900, 0x390, 0, 0xc0016900, 0x398, 0,
                   0xc0016900, 0x3b0, 0, 0xc0016900, 0x3b8, 0x4dc6c000,
                   0xc0012d00, 3, 2});
    auto clear = capture_resources(*engine, mappings, second, shaders);
    check(clear.missing.empty() && second.resources.size() == 2);
    verify(large, 65536, 63);
    verify(cmask, 4096, 107);

    // Relocated pixel header with a direct SGPR pair pointing at 28
    // extended words. Two images and three buffers exactly fill the EUD.
    {
        constexpr gpu::Address address = 0x123400000000ull;
        constexpr size_t user = 96, direct = user+56, images = direct+22, buffers = images+4;
        std::array<uint8_t, buffers+6> h{};
        auto put = [](auto& out, size_t at, auto value) {
            std::memcpy(out.data()+at, &value, sizeof(value));
        };
        h[90] = 1;
        put(h, 8, address+user);
        put(h, user, address+direct);
        put(h, user+8, address+images);
        put(h, user+32, address+buffers);
        put(h, user+40, uint16_t{28});
        put(h, user+44, uint16_t{11});
        put(h, user+46, uint16_t{2});
        put(h, user+52, uint16_t{3});
        put(h, direct+10, uint16_t{28});
        put(h, images, uint16_t{32});
        put(h, images+2, uint16_t{40});
        put(h, buffers, uint16_t{0x8030});
        put(h, buffers+2, uint16_t{0x8034});
        put(h, buffers+4, uint16_t{0x8038});
        const auto layout = gpu::indexed_pixel_layout(address,h);
        check(layout && layout->pointer == 28 && layout->words == 28);
        check(layout->images == std::vector<gpu::Word>{0,8});
        check(layout->buffers == std::vector<gpu::Word>{16,20,24});
        auto direct_ps = h;
        put(direct_ps,user+40,uint16_t{0});
        put(direct_ps,direct+10,uint16_t{0xffff});
        put(direct_ps,images,uint16_t{0});
        put(direct_ps,images+2,uint16_t{0x8008});
        for (size_t i=0;i<3;++i) put(direct_ps,buffers+2*i,uint16_t(0x800c+4*i));
        const auto direct_layout = gpu::captured_pixel_layout(address,direct_ps);
        check(direct_layout && !direct_layout->words && direct_layout->direct_images == std::vector<gpu::Word>{0});
        check(!gpu::indexed_pixel_layout(address,direct_ps));
        put(direct_ps,direct+10,uint16_t{28});
        check(!gpu::captured_pixel_layout(address,direct_ps));
        auto large = h;
        put(large,user+40,uint16_t{256});
        put(large,images+2,uint16_t{280});
        const auto edge = gpu::indexed_pixel_layout(address,large);
        check(edge && edge->images.back() == 248);
        put(large,images+2,uint16_t{281});
        check(!gpu::indexed_pixel_layout(address,large));
        put(large,user+40,uint16_t{257});
        check(!gpu::indexed_pixel_layout(address,large));
        auto mixed = h;
        put(mixed, images, uint16_t{4});
        put(mixed, buffers, uint16_t{0x8000});
        const auto split = gpu::indexed_pixel_layout(address,mixed);
        check(split && split->direct_images == std::vector<gpu::Word>{4} &&
              split->direct_buffers == std::vector<gpu::Word>{0} &&
              split->images == std::vector<gpu::Word>{8} &&
              split->buffers == std::vector<gpu::Word>{20,24});

        auto reject = [&](size_t at, auto value) {
            auto bad = h;
            put(bad, at, value);
            check(!gpu::indexed_pixel_layout(address,bad));
        };
        check(!gpu::indexed_pixel_layout(0,h));
        check(!gpu::indexed_pixel_layout(address+1,h));
        check(!gpu::indexed_pixel_layout(address,std::span(h).first(95)));
        reject(90, uint8_t{2});
        reject(8, address-8);
        reject(8, address+user+1);
        reject(user, address+h.size()-20);
        reject(user+8, address+h.size()-2);
        reject(user+32, address+buffers+2);
        reject(user+8, address+direct); // Overlapping sections.
        reject(user+42, uint16_t{1});
        reject(user+44, uint16_t{10});
        reject(direct+10, uint16_t{31}); // No room for both pointer words.
        reject(user+40, uint16_t{27});    // Final buffer exceeds the EUD.
        reject(images+2, uint16_t{56});  // Last eight-word image exceeds it too.
        reject(images, uint16_t{28});    // Direct image straddles the EUD boundary.
        reject(buffers, uint16_t{48});   // Constant buffer marker is required.
        reject(images+2, uint16_t{36});  // Images overlap in extended storage.
        reject(buffers, uint16_t{0x801c}); // Direct buffer overlaps the pointer.
        reject(buffers, uint16_t{0x8024}); // Buffer overlaps the first extended image.

        // Register a fresh relative header through the actual relocation path.
        // Its EUD has one T# followed by one three-record float4 descriptor.
        constexpr uint32_t ph = slot+8192, pc = base+0x700000, eud = pc+256;
        constexpr uint32_t cb = pc+512, tex = pc+1024, index = pc+2048;
        constexpr size_t pairs = 184;
        std::array<uint8_t,pairs+16> shader{};
        put(shader, 0, 0x34333231u);
        put(shader, 4, 0x18u);
        put(shader, 8, uint64_t(user-8));
        put(shader, 32, uint64_t(pairs-32));
        put(shader, 64, uint32_t(shader.size()));
        put(shader, 68, 16u);
        shader[90] = 1;
        shader[92] = 2;
        put(shader, user, uint64_t(direct-user));
        put(shader, user+8, uint64_t(images-(user+8)));
        put(shader, user+32, uint64_t(buffers-(user+32)));
        put(shader, user+40, uint16_t{12});
        put(shader, user+44, uint16_t{11});
        put(shader, user+46, uint16_t{2});
        put(shader, user+52, uint16_t{1});
        put(shader, direct+10, uint16_t{28});
        put(shader, images, uint16_t{32});
        put(shader, images+2, uint16_t{4});
        put(shader, buffers, uint16_t{0x8028});
        put(shader, pairs, 8u);
        put(shader, pairs+8, 9u);
        write(ph,shader);
        write(pc,std::array<uint32_t,4>{0xbf810000});
        services::ScopedShader registry;
        check(!registry.create(engine->memory(),slot+32,ph,pc,[](auto...) { return true; }));
        std::array<uint32_t,12> extended{
            tex>>8,56u<<20,0,0x90100fac,0,0x700000,0,0, cb,16u<<16,3,0x4dfac};
        const std::array<uint32_t,12> records{1,2,3,4,5,6,7,8,9,10,11,12};
        std::array<uint8_t,256> tile{};
        tile.fill(0x69);
        write(eud,extended);
        write(cb,records);
        write(tex,tile);
        write(index,std::array<uint16_t,3>{0,1,2});
        auto observe = [&](uint32_t hi, uint32_t rsrc, uint32_t pointer_hi) {
            // Stale words 30 and 31 would turn a pointer into a spurious V#.
            second = make({0xc0047600,8,pc>>8,hi,0,rsrc,
                           0xc0047600,0x28,eud,pointer_hi,1,0x4dfac,
                           0xc0002f00,1, 0xc0012600,index,0, 0xc0001300,3,
                           0xc0017a00,0x20000243,0x400, 0xc0033500,3,0,3,0});
            auto ranges = capture_resources(*engine,mappings,second,registry);
            check(ranges.overflow.empty());
            return ranges.missing;
        };
        auto present = [&](uint32_t at) {
            return std::ranges::find(second.resources,at,&gpu::Resource::address) != second.resources.end();
        };
        auto exact = [&](uint32_t at, const auto& expected) {
            auto it = std::ranges::find(second.resources,at,&gpu::Resource::address);
            check(it != second.resources.end() && it->bytes.size() == sizeof(expected) &&
                  !std::memcmp(it->bytes.data(),expected.data(),sizeof(expected)));
        };
        check(observe(0,30u<<1,0).empty());
        check(present(ph) && present(pc) && present(index));
        exact(eud,extended);
        exact(cb,records);
        exact(tex,tile);
        // A single-level sRGB view can be direct or extended. Both
        // preserve the complete four-tile footprint with no mip tail.
        {
            constexpr uint32_t a = pc+0x11000, b = pc+0x16000;
            std::array<uint8_t,16384> first_tile{}, second_tile{};
            first_tile.fill(0x31);
            second_tile.fill(0x92);
            write(a,first_tile);
            write(b,second_tile);
            auto table = extended;
            const std::array<uint32_t,8> srgb{a>>8,0xc8200000,0xfc00f,0x90500f2e,0,0x700000,0,0};
            std::ranges::copy(srgb,table.begin());
            write(eud,table);
            second = make({0xc0047600,8,pc>>8,0,0,30u<<1,
                           0xc0087600,0x10,b>>8,0xc8200000,0xfc00f,0x90500f2e,0,0x700000,0,0,
                           0xc0027600,0x28,eud,0,
                           0xc0002f00,1, 0xc0012600,index,0, 0xc0001300,3,
                           0xc0017a00,0x20000243,0x400, 0xc0033500,3,0,3,0});
            auto captured = capture_resources(*engine,mappings,second,registry);
            check(captured.overflow.empty() && captured.missing.empty());
            exact(a,first_tile);
            exact(b,second_tile);
            write(eud,extended);
        }
        // A primitive has a separate user bank. Its extended pointer
        // and two fetch pointers must all fit and be disjoint from T#s.
        {
            constexpr uint32_t vh = ph+256, vc = pc+4096;
            std::array<uint8_t,pairs+24> vs{};
            std::ranges::copy(shader,vs.begin());
            vs[90] = 2;
            put(vs,64,uint32_t(vs.size()));
            put(vs,48,uint64_t(pairs+16-48));
            put(vs,80,1u);
            put(vs,pairs,0xc8u);
            put(vs,pairs+8,0xc9u);
            std::fill_n(vs.begin()+direct,22,0xff);
            put(vs,direct+10,uint16_t{24});
            put(vs,direct+16,uint16_t{26});
            put(vs,direct+20,uint16_t{28});
            write(vh,vs);
            services::ScopedShader vertices;
            check(!vertices.create(engine->memory(),slot+40,vh,vc,[](auto...) { return true; }));
            auto direct_vs = vs;
            engine->read(vh,vs);
            auto vertex = gpu::indexed_vertex_layout(vh,vs);
            check(vertex && vertex->pointer==24 && vertex->words==12 &&
                  vertex->images==std::vector<gpu::Word>{0} &&
                  vertex->direct_images==std::vector<gpu::Word>{4} &&
                  vertex->buffers==std::vector<gpu::Word>{8});
            check(!gpu::indexed_pixel_layout(vh,vs) && !gpu::indexed_compute_layout(vh,vs));
            auto malformed = [&](size_t field, uint16_t value) {
                auto bad = vs;
                put(bad,field,value);
                check(!gpu::indexed_vertex_layout(vh,bad));
            };
            malformed(direct+10,26);
            malformed(direct+16,28);
            malformed(direct+20,31);
            malformed(direct,0);
            malformed(images+2,20);
            malformed(buffers,0x801c);
            for (auto [count,hi] : {std::pair{30u,0u},{29u,0u},{25u,0u},{30u,0x100u}}) {
                second = make({0xc0027600,0xc8,vc>>8,hi,0xc0017600,0x8b,count<<1,
                               0xc0087600,0x90,texture>>8,0xc3800000,0x3fc03f,0x90980f2e,0,0x700080,0,0,
                               0xc0067600,0xa4,eud,0,0,0,0,0,
                               0xc0002f00,1,0xc0012600,index,0,0xc0001300,3,
                               0xc0017a00,0x20000243,0x400,0xc0033500,3,0,3,0});
                const auto result = capture_resources(*engine,mappings,second,vertices);
                check(result.overflow.empty());
                if (count==30 && !hi) {
                    check(result.missing.empty() && present(texture));
                    const auto mip = std::ranges::find(second.resources,texture,&gpu::Resource::address);
                    check(mip->bytes.size()==6*65536);
                    exact(eud,extended);
                    exact(tex,tile);
                    exact(cb,records);
                } else check(!present(eud) && !present(tex) && !present(cb) && !present(texture));
            }
            auto observe_buffer = [&](uint32_t stride, uint32_t control, uint32_t address) {
                auto table = extended;
                table[8] = address;
                table[9] = stride<<16;
                table[10] = sizeof(records)/stride;
                table[11] = control;
                write(eud,table);
                second = make({0xc0027600,0xc8,vc>>8,0,0xc0017600,0x8b,60,
                               0xc0067600,0xa4,eud,0,0,0,0,0,
                               0xc0002f00,1,0xc0012600,index,0,0xc0001300,3,
                               0xc0017a00,0x20000243,0x400,0xc0033500,3,0,3,0});
                const auto result = capture_resources(*engine,mappings,second,vertices);
                check(result.overflow.empty());
                exact(eud,table);
                return result.missing;
            };
            for (const auto [stride,control] : std::array<std::pair<uint32_t,uint32_t>,7>{{
                     {2,0xb204},{2,0xd204},{4,0x16204},{4,0x1d22c},
                     {4,0x38fac},{4,0x39fac},{8,0x47fac}}}) {
                check(observe_buffer(stride,control,cb).empty());
                exact(cb,records);
                check(observe_buffer(stride*2,control,cb).empty() && !present(cb));
            }
            check(observe_buffer(4,0x16205,cb).empty() && !present(cb));
            check(!observe_buffer(2,0xb204,cb+1).empty() && !present(cb+1));
            check(!observe_buffer(8,0x47fac,0x50000000).empty() && !present(0x50000000));
            write(eud,extended);

            // A direct-only vertex header declares the color V# at 12.
            // The same encoding at user 16 must not be followed.
            put(direct_vs,user+40,uint16_t{0});
            put(direct_vs,direct+10,uint16_t{0xffff});
            put(direct_vs,images,uint16_t{0x8000});
            put(direct_vs,images+2,uint16_t{0x8004});
            put(direct_vs,buffers,uint16_t{0x800c});
            write(vh,direct_vs);
            services::ScopedShader direct_registry;
            check(!direct_registry.create(engine->memory(),slot+40,vh,vc,[](auto...) { return true; }));
            engine->read(vh,direct_vs);
            check(gpu::captured_vertex_layout(vh,direct_vs) && !gpu::indexed_vertex_layout(vh,direct_vs));
            second = make({0xc0027600,0xc8,vc>>8,0,0xc0017600,0x8b,60,
                           0xc0087600,0x98,cb,4u<<16,12,0x38fac,tex,4u<<16,12,0x38fac,
                           0xc0002f00,1,0xc0012600,index,0,0xc0001300,3,
                           0xc0017a00,0x20000243,0x400,0xc0033500,3,0,3,0});
            const auto direct_only = capture_resources(*engine,mappings,second,direct_registry);
            check(direct_only.missing.empty() && !present(tex) && !present(eud));
            exact(cb,records);
        }
        // A direct T# at user word 4 also appears in the registered Sharp
        // layout. It does not require a separate indexed fetch shader.
        for (uint32_t count : {11u,12u}) {
            second = make({0xc0047600,8,pc>>8,0,0,count<<1,
                           0xc0087600,0x10,texture>>8,7u<<20,0,0x90900204,0,0x700000,0,0,
                           0xc0002f00,1,0xc0012600,index,0,0xc0001300,3,
                           0xc0017a00,0x20000243,0x400,0xc0033500,3,0,3,0});
            const auto direct_capture = capture_resources(*engine,mappings,second,registry);
            check(direct_capture.missing.empty() && direct_capture.overflow.empty());
            check(present(texture) == (count == 12) && !present(eud));
        }
        // Registered EUD images use the same data-plane proof as direct T#s.
        const auto original_extended = extended;
        constexpr uint32_t chain = base + (32u << 20), bytes = 171u << 16;
        write(slot,uint64_t(chain));
        check(!mappings.map(*engine,{.rdi=slot,.rsi=bytes,.rdx=0x32,.rcx=0x10,
                                     .r8=32u<<20},all,all));
        write(slot,uint64_t(base));
        write(chain+0x500,uint8_t{0x31}); // L10
        write(chain+0x2b0000,uint8_t{0x82}); // L0
        write(chain+bytes-1,uint8_t{0x9d});
        // The pixel layout declares exactly one direct and one extended
        // image. Neither may authorize sampling outside its live bank.
        {
            std::array<uint8_t,1536> faces{};
            for (unsigned i=0;i<6;++i) faces[i*256]=uint8_t(1+i);
            faces.back()=42;
            write(texture,faces);
            const std::array<uint32_t,8> cube{texture>>8,56u<<20,0,0xb0100f2e,5,0x700000,0,0};
            const std::array<uint32_t,8> levels{chain>>8,0xc0d00000,0x1ffc1ff,0x909a0204,0,0x7000a0,0,0};
            for (bool direct_cube : {true,false}) {
                auto table = extended;
                std::ranges::copy(direct_cube ? levels : cube,table.begin());
                write(eud,table);
                auto view = direct_cube ? cube : levels;
                for (unsigned n : {11u,12u,29u,30u}) {
                    second = make({0xc0047600,8,pc>>8,0,0,n<<1,
                                   0xc0047600,0x28,eud,0,1,0x4dfac,0xc0087600,0x10});
                    auto& words = second.commands.words;
                    words.insert(words.end(),view.begin(),view.end());
                    words.insert(words.end(),{0xc0002f00,1,0xc0012600,index,0,0xc0001300,3,
                                 0xc0017a00,0x20000243,0x400,0xc0033500,3,0,3,0});
                    auto result = capture_resources(*engine,mappings,second,registry);
                    check(result.missing.empty());
                    if (n>=(direct_cube ? 12u : 30u)) exact(texture,faces);
                    else check(!present(texture));
                    if (n>=(direct_cube ? 30u : 12u)) {
                        check(result.overflow.size()==1 && result.overflow[0].address==chain &&
                              result.overflow[0].bytes.size()==bytes && result.overflow[0].bytes.back()==0x9d);
                    } else check(result.overflow.empty());
                }
            }
        }
        // Standard4KB BC3 sRGB, 64x64. L1..L6 share the first tile,
        // followed by one 16x16-block L0 tile. Preserve the low tile bits.
        {
            constexpr uint32_t full = chain+0x51000, truncated = chain+bytes-4096;
            std::array<uint8_t,8192> pixels{};
            pixels.front()=0x31;
            pixels[4096]=0x52;
            pixels.back()=0x73;
            write(full,pixels);
            for (bool direct_image : {false,true}) {
                for (auto at : {full,truncated}) {
                    const std::array<uint32_t,8> bc3{at>>8,0xcae00000,0xfc00f,0x90560fac,0,0x700060,0,0};
                    second = make({0xc0047600,8,pc>>8,0,0,(direct_image ? 12u : 30u)<<1});
                    auto& words = second.commands.words;
                    if (direct_image) {
                        words.insert(words.end(),{0xc0087600,0x10});
                        words.insert(words.end(),bc3.begin(),bc3.end());
                    } else {
                        auto table = extended;
                        std::ranges::copy(bc3,table.begin());
                        write(eud,table);
                        words.insert(words.end(),{0xc0027600,0x28,eud,0});
                    }
                    words.insert(words.end(),{0xc0002f00,1,0xc0012600,index,0,0xc0001300,3,
                                 0xc0017a00,0x20000243,0x400,0xc0033500,3,0,3,0});
                    const auto out = capture_resources(*engine,mappings,second,registry);
                    check(out.overflow.empty());
                    if (at==full) {
                        check(out.missing.empty());
                        exact(full,pixels);
                    } else {
                        check(out.missing.size()==1 && out.missing.front().address==at &&
                              out.missing.front().bytes==pixels.size() && !present(at));
                    }
                }
            }
            write(eud,extended);
        }
        // The smaller chain fits in the main snapshot. Its final byte
        // precedes the sentinel marking the 2048 chain's base level.
        {
            constexpr size_t small = 43u << 16;
            write(chain+small-1,uint8_t{0x67});
            second = make({0xc0047600,8,pc>>8,0,0,12u<<1,0xc0087600,0x10,
                           chain>>8,0xc0d00000,0xffc0ff,0x90990204,0,0x700090,0,0,
                           0xc0002f00,1,0xc0012600,index,0,0xc0001300,3,
                           0xc0017a00,0x20000243,0x400,0xc0033500,3,0,3,0});
            auto result = capture_resources(*engine,mappings,second,registry);
            check(result.missing.empty() && result.overflow.empty());
            auto image = std::ranges::find(second.resources,chain,&gpu::Resource::address);
            check(image!=second.resources.end() && image->bytes.size()==small &&
                  image->bytes.back()==0x67);
        }
        // R8_UNORM with 000R selectors uses one byte per texel. A
        // 1024-square view occupies sixteen standard 64 KiB tiles.
        {
            constexpr uint32_t size = 16u*65536;
            write(chain+size-1,uint8_t{0x57});
            const std::array<uint32_t,8> alpha{chain>>8,0xc0100000,0xffc0ff,0x90900800,0,0x700000,0,0};
            for (bool direct_image : {false,true}) {
                auto table = extended;
                if (!direct_image) std::ranges::copy(alpha,table.begin());
                write(eud,table);
                const uint32_t count = direct_image ? 12 : 30;
                for (auto n : {count-1,count}) {
                    second = make({0xc0047600,8,pc>>8,0,0,n<<1});
                    auto& words = second.commands.words;
                    if (direct_image) {
                        words.insert(words.end(),{0xc0087600,0x10});
                        words.insert(words.end(),alpha.begin(),alpha.end());
                    } else words.insert(words.end(),{0xc0047600,0x28,eud,0,1,0x4dfac});
                    words.insert(words.end(),{0xc0002f00,1,0xc0012600,index,0,0xc0001300,3,
                                 0xc0017a00,0x20000243,0x400,0xc0033500,3,0,3,0});
                    const auto out = capture_resources(*engine,mappings,second,registry);
                    check(out.missing.empty() && out.overflow.empty());
                    if (n < count) check(!present(chain));
                    else {
                        const auto it = std::ranges::find(second.resources,chain,&gpu::Resource::address);
                        check(it!=second.resources.end() && it->bytes.size()==size &&
                              it->bytes[0x500]==0x31 && it->bytes.back()==0x57);
                    }
                }
            }
            for (auto field : {0,1,2,4,5,6,7}) {
                auto table = extended;
                std::ranges::copy(alpha,table.begin());
                table[field] ^= field==1 ? (4u<<20) : field==2 ? (1u<<12) : 1u;
                write(eud,table);
                const auto bad = observe(0,30u<<1,0);
                check(bad.size()==1 && bad[0].address==(table[0]<<8) && bad[0].bytes==4 && !present(chain));
            }
        }
        // Single-level standard BGRA8 sRGB. Both dimensions round up
        // independently, including the padding in the final 64 KiB tile.
        {
            constexpr uint32_t size = 23u*6*65536;
            write(chain+size-1,uint8_t{0x73});
            const std::array<uint32_t,8> srgb{chain>>8,130u<<20,(671u<<14)|725u,
                                               0x90900f2e,0,0x700000,0,0};
            for (bool direct_image : {false,true}) {
                auto table = extended;
                if (!direct_image) std::ranges::copy(srgb,table.begin());
                write(eud,table);
                const uint32_t count = direct_image ? 12 : 30;
                second = make({0xc0047600,8,pc>>8,0,0,count<<1});
                auto& words = second.commands.words;
                if (direct_image) {
                    words.insert(words.end(),{0xc0087600,0x10});
                    words.insert(words.end(),srgb.begin(),srgb.end());
                } else words.insert(words.end(),{0xc0047600,0x28,eud,0,1,0x4dfac});
                words.insert(words.end(),{0xc0002f00,1,0xc0012600,index,0,0xc0001300,3,
                             0xc0017a00,0x20000243,0x400,0xc0033500,3,0,3,0});
                const auto out = capture_resources(*engine,mappings,second,registry);
                check(out.missing.empty() && out.overflow.size()==1 && out.overflow[0].address==chain &&
                      out.overflow[0].bytes.size()==size && out.overflow[0].bytes.back()==0x73);
            }
            auto table = extended;
            std::ranges::copy(srgb,table.begin());
            table[5] |= 0x10;
            write(eud,table);
            const auto bad = observe(0,30u<<1,0);
            check(bad.size()==1 && bad[0].address==chain && bad[0].bytes==4 && !present(chain));
        }
        // A packed RGB11 cube owns six full mip chains and their DCC keys.
        {
            constexpr uint32_t size = 36u*65536, keys = chain+size;
            std::array<uint8_t,size/256> metadata{};
            metadata.front() = 0xff;
            metadata.back() = 0x53;
            write(keys,metadata);
            write(chain+size-1,uint8_t{0xb4});
            std::array<uint32_t,8> cube{chain>>8,0xc2400000,0x3fc03f,0xb1b803ac,5,0x700080,0x6b0000,keys>>16};
            auto verify_cube = [&] {
                const auto it = std::ranges::find(second.resources,chain,&gpu::Resource::address);
                check(it!=second.resources.end() && it->bytes.size()==size &&
                      it->bytes[0x500]==0x31 && it->bytes.back()==0xb4);
                exact(keys,metadata);
            };
            for (unsigned count : {11u,12u}) {
                second = make({0xc0047600,8,pc>>8,0,0,count<<1,0xc0087600,0x10});
                auto& words = second.commands.words;
                words.insert(words.end(),cube.begin(),cube.end());
                words.insert(words.end(),{0xc0002f00,1,0xc0012600,index,0,0xc0001300,3,
                             0xc0017a00,0x20000243,0x400,0xc0033500,3,0,3,0});
                const auto result = capture_resources(*engine,mappings,second,registry);
                check(result.missing.empty() && result.overflow.empty());
                if (count==12) verify_cube();
                else check(!present(chain) && !present(keys));
            }
            auto table = extended;
            std::ranges::copy(cube,table.begin());
            write(eud,table);
            check(observe(0,30u<<1,0).empty());
            verify_cube();
            table[4] = 4;
            write(eud,table);
            const auto bad = observe(0,30u<<1,0);
            check(bad.size()==1 && bad[0].address==chain && bad[0].bytes==4 &&
                  !present(chain) && !present(keys));
        }
        {
            std::array<uint8_t,4096> block{9,11,53,77};
            block.back() = 0x81;
            write(texture,block);
            const std::array<uint32_t,8> unit{texture>>8,56u<<20,0,0xa0500f2e,0,0x700000,0,0};
            auto table = extended;
            std::ranges::copy(unit,table.begin());
            write(eud,table);
            check(observe(0,30u<<1,0).empty());
            exact(eud,table);
            exact(texture,block);
            check(observe(0,29u<<1,0).empty() && !present(texture));
            table[4] = 1; // Not a unit volume.
            write(eud,table);
            const auto missing = observe(0,30u<<1,0);
            check(missing.size() == 1 && missing.front().address == texture && !present(texture));
            for (uint32_t count : {11u,12u}) {
                second = make({0xc0047600,8,pc>>8,0,0,count<<1,
                               0xc0087600,0x10,texture>>8,56u<<20,0,0xa0500f2e,0,0x700000,0,0,
                               0xc0002f00,1,0xc0012600,index,0,0xc0001300,3,
                               0xc0017a00,0x20000243,0x400,0xc0033500,3,0,3,0});
                const auto result = capture_resources(*engine,mappings,second,registry);
                check(result.missing.empty() && result.overflow.empty());
                if (count == 12) exact(texture,block);
                else check(!present(texture));
            }
        }
        {
            std::array<uint8_t,65536> volume{};
            volume.front() = 0x21;
            volume.back() = 0x82;
            write(texture,volume);
            auto table = extended;
            const std::array<uint32_t,8> linear{texture>>8,0xc3800000,0x3c003,0xa0000f2e,15,0x700000,0,0};
            std::ranges::copy(linear,table.begin());
            write(eud,table);
            check(observe(0,30u<<1,0).empty());
            exact(texture,volume);
            check(observe(0,29u<<1,0).empty() && !present(texture));
            table[6] = 1;
            write(eud,table);
            const auto missing = observe(0,30u<<1,0);
            check(missing.size() == 1 && missing.front().address == texture && !present(texture));
            for (uint32_t count : {11u,12u}) {
                second = make({0xc0047600,8,pc>>8,0,0,count<<1,
                               0xc0087600,0x10,texture>>8,0xc3800000,0x3c003,0xa0000f2e,15,0x700000,0,0,
                               0xc0002f00,1,0xc0012600,index,0,0xc0001300,3,
                               0xc0017a00,0x20000243,0x400,0xc0033500,3,0,3,0});
                const auto result = capture_resources(*engine,mappings,second,registry);
                check(result.missing.empty() && result.overflow.empty());
                if (count == 12) exact(texture,volume);
                else check(!present(texture));
            }
        }
        constexpr uint32_t eud_keys = base+0x60000;
        auto observe_image = [&](uint32_t format, uint32_t control, bool dcc) {
            extended[0] = texture>>8;
            extended[1] = (format<<20)|(3u<<30);
            extended[2] = 0x1fc01f; // 128 x 128
            extended[3] = control;
            extended[6] = dcc ? 0x6b0000 : 0;
            extended[7] = dcc ? eud_keys>>16 : 0;
            write(eud,extended);
            check(observe(0,30u<<1,0).empty());
            const auto it = std::ranges::find(second.resources,texture,&gpu::Resource::address);
            check(it != second.resources.end() && it->bytes.size() == 65536);
            exact(eud,extended);
            if (dcc) {
                const auto keys = std::ranges::find(second.resources,eud_keys,&gpu::Resource::address);
                check(keys != second.resources.end() && keys->bytes.size() == 4096);
            }
            extended[6] ^= 1;
            write(eud,extended);
            const auto missing = observe(0,30u<<1,0);
            check(missing.size() == 1 && missing[0].address == texture && missing[0].bytes == 4);
            check(!present(texture) && !present(eud_keys));
        };
        observe_image(36,0x91b003ac,true);
        for (bool packed : {false,true}) {
            for (uint32_t count : {11u,12u}) {
                second = make({0xc0047600,8,pc>>8,0,0,count<<1,
                               0xc0087600,0x10,texture>>8,packed ? 0xc2400000u : 0xc4700000u,
                               0x1fc01f,packed ? 0x91b003acu : 0x90900facu,0,0x700000,
                               packed ? 0x6b0000u : 0u,packed ? eud_keys>>16 : 0u,
                               0xc0002f00,1,0xc0012600,index,0,0xc0001300,3,
                               0xc0017a00,0x20000243,0x400,0xc0033500,3,0,3,0});
                const auto out = capture_resources(*engine,mappings,second,registry);
                check(out.missing.empty() && out.overflow.empty());
                check(present(texture)==(count==12) && present(eud_keys)==(packed && count==12));
                if (count==12) {
                    const auto it = std::ranges::find(second.resources,texture,&gpu::Resource::address);
                    check(it->bytes.size()==(packed ? 65536u : 131072u));
                }
            }
        }
        observe_image(7,0x90900204,false);
        observe_image(56,0x90000f2e,false);
        observe_image(22,0x91800204,false);
        observe_image(5,0x91800204,false);
        observe_image(23,0x9050022c,false);
        observe_image(56,0x91b00f2e,false);
        observe_image(130,0x91b00f2e,false);
        observe_image(56,0x91b00f2e,true);
        observe_image(130,0x91b00f2e,true);
        extended = original_extended;
        extended[1] = 130u<<20;
        extended[3] = 0x90100f2e;
        write(eud,extended);
        check(observe(0,30u<<1,0).empty());
        exact(eud,extended);
        exact(tex,tile);
        extended[1] = 56u<<20;
        extended[3] = 0x90100fac;
        write(eud,extended);
        constexpr auto args = index+32;
        write(args,std::array<uint32_t,5>{3,1,0,0,0});
        second = make({0xc0047600,8,pc>>8,0,0,30u<<1,
                       0xc0047600,0x28,eud,0,1,0x4dfac,
                       0xc0021100,1,args,0, 0xc0012600,index,0, 0xc0001300,3, 0xc0002a00,0,
                       0xc0032500,0,0,1,0});
        const auto indirect = capture_resources(*engine,mappings,second,registry);
        check(indirect.missing.empty() && indirect.overflow.empty() && present(args));
        exact(eud,extended);
        exact(tex,tile);
        check(observe(0x100,30u<<1,0).empty()); // Same address, stale program HI flags.
        check(!present(eud) && !present(cb) && !present(tex));
        check(observe(0,29u<<1,0).empty());
        check(!present(eud) && !present(cb) && !present(tex));
        // Even when all 32 words are live, the pointer cannot double as a V#.
        for (auto rsrc : {30u<<1, 1u<<27}) {
            const auto invalid = observe(0,rsrc,16u<<16);
            check(invalid.size() == 1 && invalid.front().address == ((uint64_t{16}<<48)|eud) &&
                  invalid.front().bytes == sizeof(extended));
            check(!present(eud) && !present(cb) && !present(tex));
        }
        // Compute-only typed V#s must not turn a pixel EUD slot into a buffer.
        for (auto stride : {4u,16u}) {
            auto pixel = extended;
            pixel[9] = stride<<16;
            pixel[11] = 0x5204;
            write(eud,pixel);
            check(observe(0,30u<<1,0).empty() && !present(cb));
            exact(eud,pixel);
            exact(tex,tile);
        }
        extended[8] = cb+1;
        write(eud,extended);
        const auto invalid = observe(0,30u<<1,0);
        check(invalid.size() == 1 && invalid.front().address == cb+1 && invalid.front().bytes == 4);
        check(!present(cb) && !present(cb+1));
        exact(eud,extended);
        exact(tex,tile);

        // A compute EUD can include a read-write V# and a constant buffer.
        // The same table is not a valid pixel layout.
        shader[90] = 0;
        put(shader,user+8,uint64_t{0});
        put(shader,user+16,uint64_t(images-(user+16)));
        put(shader,user+40,uint16_t{8});
        put(shader,user+46,uint16_t{0});
        put(shader,user+48,uint16_t{1});
        put(shader,direct+10,uint16_t{4});
        put(shader,images,uint16_t{0x8020});
        put(shader,buffers,uint16_t{0x8024});
        put(shader,pairs,0x20cu);
        put(shader,pairs+8,0x20du);
        write(ph,shader);
        services::ScopedShader compute;
        check(!compute.create(engine->memory(),slot+32,ph,pc,[](auto...) { return true; }));
        const std::array<uint32_t,8> table{tex,4u<<16,64,0x14204, cb,16u<<16,3,0x4dfac};
        write(eud,table);
        auto dispatch = [&](uint32_t hi, uint32_t words, uint32_t missing = 0) {
            second = make({0xc0027602,0x20c,pc>>8,hi, 0xc0017602,0x213,words<<1,
                           0xc0027602,0x244,eud,0, 0xc0031502,1,1,1,0x41});
            auto result = capture_resources(*engine,mappings,second,compute);
            check(result.overflow.empty());
            if (missing) {
                check(result.missing.size() == 1 && result.missing.front().address == missing &&
                      result.missing.front().bytes == tile.size());
            } else check(result.missing.empty());
        };
        dispatch(0,8);
        exact(eud,table);
        exact(cb,records);
        exact(tex,tile);
        auto halfwords = table;
        halfwords[1] = 2u<<16;
        halfwords[2] = 128;
        halfwords[3] = 0xb204;
        write(eud,halfwords);
        dispatch(0,8);
        exact(eud,halfwords);
        exact(tex,tile);
        // A 0x5204 V# in the declared compute EUD reads stride * records.
        // Ignore unknown pairs without dropping the valid neighboring buffer.
        for (auto stride : {4u,16u}) {
            auto typed = table;
            typed[1] = stride<<16;
            typed[2] = uint32_t(tile.size())/stride;
            typed[3] = 0x5204;
            write(eud,typed);
            dispatch(0,8);
            exact(eud,typed);
            exact(tex,tile);
            exact(cb,records);
            dispatch(0,5);
            check(!present(eud) && !present(tex) && !present(cb));
            for (auto field : {1u,2u,3u}) {
                auto bad = typed;
                bad[field] = field == 1 ? 8u<<16 : field == 2 ? 0u : 0x5205u;
                write(eud,bad);
                dispatch(0,8);
                exact(eud,bad);
                exact(cb,records);
                check(!present(tex));
            }
            typed[0] += 2;
            write(eud,typed);
            dispatch(0,8,tex+2);
            check(!present(tex+2));
        }
        write(eud,table);
        auto relocated = shader;
        engine->read(ph,relocated);
        check(!gpu::indexed_pixel_layout(ph,relocated));
        relocated[90] = 1;
        check(!gpu::indexed_pixel_layout(ph,relocated));
        relocated[90] = 0;
        put(relocated,images,uint16_t{32});
        check(!gpu::indexed_compute_layout(ph,relocated));
        second = make({0xc0027602,0x20c,pc>>8,0,
                       0xc0047602,0x244,eud,4u<<16,2,0x14204, 0xc0031502,1,1,1,0x41});
        const auto absent_count = capture_resources(*engine,mappings,second,compute);
        check(absent_count.missing.empty() && !present(eud));
        dispatch(0,5);
        check(!present(eud) && !present(cb) && !present(tex));
        dispatch(0x100,8);
        check(!present(eud) && !present(cb) && !present(tex));

        // A registered compute program can combine an extended T# and a
        // constant V#. Capture the table independently of write permission.
        put(shader,user+40,uint16_t{12});
        put(shader,images,uint16_t{32});
        put(shader,buffers,uint16_t{0x8028});
        write(ph,shader);
        write(eud,original_extended);
        services::ScopedShader mixed_registry;
        check(!mixed_registry.create(engine->memory(),slot+32,ph,pc,[](auto...) { return true; }));
        for (unsigned n : {5u,6u}) {
            second = make({0xc0027602,0x20c,pc>>8,0, 0xc0017602,0x213,n<<1,
                           0xc0027602,0x244,eud,0, 0xc0031502,1,1,1,0x41});
            const auto result = capture_resources(*engine,mappings,second,mixed_registry);
            check(result.missing.empty() && result.overflow.empty());
            if (n==5) check(!present(eud) && !present(cb) && !present(tex));
            else {
                exact(eud,original_extended);
                exact(cb,records);
                exact(tex,tile);
            }
        }

        // A single SW_4KB_S block is only valid for a sampled volume.
        {
            auto read_shader=shader;
            put(read_shader,user+8,uint64_t(images-(user+8)));
            put(read_shader,user+16,uint64_t{0});
            put(read_shader,user+46,uint16_t{1});
            put(read_shader,user+48,uint16_t{0});
            write(ph,read_shader);
            services::ScopedShader reader;
            check(!reader.create(engine->memory(),slot+32,ph,pc,[](auto...) { return true; }));
            auto unit=original_extended;
            unit[0]=texture>>8;
            unit[3]=0xa0500f2e;
            std::array<uint8_t,4096> block{4,8,16,32};
            block.back()=0xef;
            write(texture,block);
            write(eud,unit);
            for (unsigned n : {5u,6u}) {
                second = make({0xc0027602,0x20c,pc>>8,0,0xc0017602,0x213,n<<1,
                               0xc0027602,0x244,eud,0,0xc0031502,1,1,1,0x41});
                auto result = capture_resources(*engine,mappings,second,reader);
                check(result.missing.empty() && result.overflow.empty());
                if (n==6) exact(texture,block);
                else check(!present(texture));
            }
            write(ph,shader);
            services::ScopedShader restored;
            check(!restored.create(engine->memory(),slot+32,ph,pc,[](auto...) { return true; }));
            second = make({0xc0027602,0x20c,pc>>8,0,0xc0017602,0x213,6u<<1,
                           0xc0027602,0x244,eud,0,0xc0031502,1,1,1,0x41});
            const auto rw = capture_resources(*engine,mappings,second,restored);
            check(rw.missing.empty() && rw.overflow.empty() && !present(texture));
            exact(eud,unit);
        }
        // A writable dense RG16_UINT T# can be the only reference to
        // the destination. Do not rely on a prior render target snapshot.
        auto dense = original_extended;
        dense[1] = 0xc1b00000;
        dense[2] = 15; // 64 x 1, one complete 256-byte row
        dense[3] = 0x9000022c;
        write(eud,dense);
        auto observe_dense = [&](const auto& registry, unsigned count, bool direct_slot) {
            second = make({0xc0027602,0x20c,pc>>8,0, 0xc0017602,0x213,count<<1,
                           0xc0027602,0x244,eud,0, 0xc0087602,0x248,
                           tex>>8,0xc1b00000,15,0x9000022c,0,0x700000,0,0,
                           0xc0031502,1,1,1,0x41});
            const auto result = capture_resources(*engine,mappings,second,registry);
            check(result.missing.empty() && result.overflow.empty());
            if (count < (direct_slot ? 16u : 6u)) check(!present(tex));
            else exact(tex,tile);
        };
        observe_dense(mixed_registry,5,false);
        observe_dense(mixed_registry,6,false);
        // A single selected R16_FLOAT level still depends on the whole
        // tiled chain. Keep its base, shared tail and last byte observable.
        auto observe_r16 = [&](const auto& registered, bool direct_slot) {
            const unsigned words = direct_slot ? 16 : 6;
            auto capture_level = [&](unsigned count, uint32_t at, uint32_t max_mip) {
                const std::array<uint32_t,8> view{at>>8,0xc0d00000,0x1ffc1ff,
                    direct_slot ? 0x90900204u : 0x909aa204u,0,max_mip,0,0};
                auto table = original_extended;
                if (!direct_slot) std::ranges::copy(view,table.begin());
                write(eud,table);
                second = make({0xc0027602,0x20c,pc>>8,0, 0xc0017602,0x213,count<<1,
                               0xc0027602,0x244,eud,0});
                auto& packets = second.commands.words;
                if (direct_slot) {
                    packets.insert(packets.end(),{0xc0087602,0x248});
                    packets.insert(packets.end(),view.begin(),view.end());
                }
                packets.insert(packets.end(),{0xc0031502,1,1,1,0x41});
                auto result = capture_resources(*engine,mappings,second,registered);
                if (count>=6) exact(eud,table);
                else check(!present(eud));
                return result;
            };
            auto short_bank = capture_level(words-1,chain,0x7000a0);
            check(short_bank.overflow.empty() && short_bank.missing.empty());
            auto malformed = capture_level(words,chain,0x700090);
            check(malformed.overflow.empty() && malformed.missing.size()==1 &&
                  malformed.missing.front().address==chain && malformed.missing.front().bytes==4);
            // A readable tail alone does not prove a complete backing.
            auto partial = capture_level(words,chain+65536,0x7000a0);
            check(partial.overflow.empty() && partial.missing.size()==1 &&
                  partial.missing.front().address==chain+65536 && partial.missing.front().bytes==bytes);
            auto full = capture_level(words,chain,0x7000a0);
            check(full.missing.empty() && full.overflow.size()==1 && !present(chain));
            const auto& image = full.overflow.front();
            check(image.address==chain && image.bytes.size()==bytes &&
                  image.bytes[0x500]==0x31 && image.bytes[0x2b0000]==0x82 && image.bytes.back()==0x9d);
        };
        observe_r16(mixed_registry,false);
        put(shader,images,uint16_t{8});
        write(ph,shader);
        write(eud,original_extended);
        services::ScopedShader direct_registry;
        check(!direct_registry.create(engine->memory(),slot+32,ph,pc,[](auto...) { return true; }));
        observe_dense(direct_registry,15,true);
        observe_dense(direct_registry,16,true);
        observe_r16(direct_registry,true);
        // Capture the padded output before any pixel stage samples it.
        constexpr auto half_base = chain+4096;
        constexpr size_t half_size = 4*5*4096;
        write(half_base+half_size-1,uint8_t{0x53});
        second = make({0xc0027602,0x20c,pc>>8,0,0xc0017602,0x213,16u<<1,
                       0xc0027602,0x244,eud,0,0xc0087602,0x248,
                       half_base>>8,0xc4700000,0x10c01d,0x90500fac,0,0x700000,0,0,
                       0xc0031502,1,1,1,0x41});
        auto padded = capture_resources(*engine,mappings,second,direct_registry);
        auto plane = std::ranges::find(second.resources,half_base,&gpu::Resource::address);
        check(padded.missing.empty() && padded.overflow.empty() && plane!=second.resources.end() &&
              plane->bytes.size()==half_size && plane->bytes.back()==0x53);
    }
    std::array<uint8_t, 8> actual{};
    engine->read(label, actual);
    check(std::bit_cast<uint64_t>(actual) == 77 && !engine->began_execution());
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::cerr << e.what() << '\n';
    return 1;
} catch (const gpu::Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
}
