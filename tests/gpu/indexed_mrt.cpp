#include "gpu/indexed_query.hpp"

#include <map>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("indexed MRT mismatch");
}

using Bank = std::map<Word,Word>;

Bank context(Word count) {
    using F = IndexedMrtFormat;
    constexpr F formats[]{F::bgra8_srgb,F::rg16_unorm,F::rgba32_float,F::bgra8_unorm,
                          F::rgba16_float,F::rgb10a2_unorm,F::bgra8_srgb,F::rgba16_float};
    const auto half = std::bit_cast<Word>(64.5f);
    Bank cx{{0xc,0},{0xd,0x810081},{0x94,0},{0x95,0x810081},{0xb4,0},{0xb5,0x3f800000},
            {0x10f,half},{0x110,half},{0x111,half|0x80000000},{0x112,half},
            {0x113,0x3f800000},{0x114,0},{0x204,0x1080000},{0x205,0x245},{0x207,0},
            {0x292,2},{0x2d5,0x02002000},{0x2f8,0},{0x81,0x80020003},{0x91,0x700080}};
    for (Word i=0; i<count; ++i) {
        const Word base = 0x318+15*i;
        cx[0x8e] |= 15u<<(4*i);
        cx[0x8f] = cx[0x8e];
        cx[0x1c5] |= (i==1 ? 5u : i==2 ? 9u : 4u)<<(4*i);
        cx[0x1e0+i] = 0;
        cx[base] = 0x1000*(i+1);
        cx[base+4] = Word(formats[i]);
        cx[base+6] = 0x180028;
        cx[base+13] = cx[base]+0xf00;
        cx[base+3] = cx[base+5] = cx[base+11] = cx[base+12] = 0;
        cx[0x390+i] = cx[0x3a8+i] = 1;
        cx[0x3b0+i] = (128<<14)|128;
        cx[0x3b8+i] = 0x4dc6c000;
    }
    return cx;
}

IndexedDrawStep draw(const Bank& cx) {
    std::vector<uint8_t> bytes;
    for (auto [reg,value] : cx)
        for (Word word : {reg,value})
            for (unsigned shift=0; shift<32; shift+=8) bytes.push_back(uint8_t(word>>shift));
    const std::array<uint8_t,8> uc{0x42,2,0,0,4,0,0,0};
    const std::array<Snapshot,2> snapshots{{{0x20000,bytes},{0x30000,uc}}};
    const std::array<Word,25> words{
        0xc0039f00,0x20000,0,0x80000000,Word(cx.size()),0xc0036400,0x30000,0,0x80000000,1,
        0xc0002f00,2,0xc0012600,0x40000,0,0xc0001300,9,0xc0017a00,0x20000243,0x400,
        0xc0033500,6,3,6,0};
    auto queue = CommandReducer{}.reduce_indexed({words,snapshots},0x10000);
    return std::get<IndexedDrawStep>(queue.steps.at(0));
}

void reject(std::string_view reason, auto action) {
    try { action(); }
    catch (const Error& e) {
        if (reason != e.reason) throw std::runtime_error(e.reason);
        check(e.offset == 20);
        return;
    }
    throw std::runtime_error("accepted invalid MRT");
}
}

void query_pass() {
    auto cx = context(1); // Previous color descriptors still bound.
    cx[0x8e] = cx[0x8f] = 0;
    cx[0x203] = 0;
    cx[0x200] = 0x62;
    cx[0x10] = 0xa0000183;
    cx[0x11] = 0x20000181;
    cx[0x7] = 0x800080;
    cx[0x12] = cx[0x14] = 0x1000;
    cx[0x13] = cx[0x15] = 0x2000;
    cx[0x5] = 0x3000;
    for (auto reg : {0x1a,0x1b,0x1c,0x1d,0x1e}) cx[reg] = 0;
    auto query = [](const Bank& state) {
        auto d = draw(state);
        d.occlusion_address = 0x50000;
        return d;
    };
    const auto d = query(cx);
    const auto layout = indexed_query_layout(d);
    check(!layout.write_depth && !layout.write_stencil && layout.tests.depth &&
          !layout.tests.stencil && layout.tests.compare==6 && layout.depth_only_keys);
    const auto r = indexed_query_raster(d);
    check(r.raster.width==129 && r.raster.height==129 && r.cull_front);
    std::vector<uint8_t> depth(4*65536,0x33), stencil(65536,0x80), htile(32768);
    for (size_t i=0; i<htile.size(); i+=4) {
        htile[i]=0x0f;
        htile[i+2]=0xfc;
        htile[i+3]=0xff;
    }
    const std::array<Snapshot,3> memory{{{0x100000,depth},{0x200000,stencil},{0x300000,htile}}};
    auto src = indexed_query_depth(d,memory);
    check(!src.current_fill && src.depth.data()==depth.data() &&
          src.stencil.data()==stencil.data() && src.htile.data()==htile.data());
    reject("missing_range",[&]{ indexed_query_depth(d,std::span(memory).first(2)); });
    htile[0]=0;
    reject("unsupported_indexed_htile_state",[&]{ indexed_query_depth(d,memory); });
    htile[0]=0x0f;
    auto other=d;
    other.occlusion_address += 288;
    check(same_indexed_query_attachment(d,other));
    for (auto reg : {5,0x12,0x13}) {
        auto changed=cx;
        changed[reg]=0x4000;
        if (reg==0x13) changed[0x15]=0x4000;
        check(!same_indexed_query_attachment(d,query(changed)));
    }
    for (auto reg : {0x8e,0x8f}) {
        auto active=cx;
        active[reg]=1;
        reject("unsupported_indexed_query_color",[&]{ indexed_query_raster(query(active)); });
    }
    for (auto reg : {0x200,0x203}) {
        auto writable=cx;
        writable[reg] |= reg==0x200 ? 4u : 1u;
        reject("unsupported_indexed_query_depth",[&]{ indexed_query_depth(query(writable),memory); });
    }
    other.occlusion_address=0;
    reject("invalid_indexed_query_address",[&]{ indexed_query_raster(other); });
    for (auto address : {0xfff00,0x200000,0x300000,0x40000}) {
        other.occlusion_address=address;
        reject("indexed_query_alias",[&]{ indexed_query_raster(other); });
    }
    other=d;
    other.indices.automatic=true;
    reject("invalid_index_extent",[&]{ indexed_query_raster(other); });
}

int main() {
    query_pass();
    auto cx = context(8);
    const auto step = draw(cx);
    auto layout = indexed_mrt_layout(step);
    check(layout.targets.size()==8 && layout.width==129 && layout.height==129);
    check(layout.targets[0].color.address==(Address{1}<<40)+0x100000);
    check(layout.targets[0].color.bytes==4*65536 && layout.targets[0].keys.bytes==4096);
    check(layout.targets[1].write_mask==3 && layout.targets[2].color.bytes==9*65536);
    check(layout.targets[4].color.bytes==6*65536 && layout.targets[4].keys.bytes==1536);
    std::vector<std::vector<uint8_t>> storage;
    std::vector<Snapshot> memory;
    for (const auto& t : layout.targets)
        for (auto plane : {t.color,t.keys})
            memory.push_back({plane.address,storage.emplace_back(plane.bytes,0xff)});
    storage[1].assign(4096,0x40);
    memory[1].data = storage[1];
    auto targets = indexed_mrt_targets(step,memory);
    auto state = indexed_mrt_raster(step,targets);
    check(state.cull_front && !state.cull_back && state.front_clockwise);
    check(state.raster.width==129 && state.raster.height==129 && state.raster.vertex_count==6);
    check(state.raster.left==3 && state.raster.top==2 && state.raster.scissor_width==125 &&
          state.raster.scissor_height==110);
    targets.targets.back().keys.bytes++;
    reject("invalid_mrt_attachment",[&]{ indexed_mrt_raster(step,targets); });
    storage.back().back()=0;
    reject("unsupported_mrt_keys",[&]{ indexed_mrt_targets(step,memory); });
    storage.back().back()=0xff;
    std::ranges::fill(storage.back(),0x20);
    reject("unsupported_mrt_keys",[&]{ indexed_mrt_targets(step,memory); });
    std::ranges::fill(storage.back(),0xff);
    memory.back().data = memory.back().data.first(1);
    reject("missing_range",[&]{ indexed_mrt_targets(step,memory); });
    memory.pop_back();
    reject("missing_range",[&]{ indexed_mrt_targets(step,memory); });
    memory.push_back(memory.front());
    reject("overlapping_snapshot",[&]{ indexed_mrt_targets(step,memory); });

    auto bad = [&](Word reg, Word value, std::string_view why) {
        auto bank = cx;
        bank[reg]=value;
        const auto changed = draw(bank);
        reject(why,[&]{ indexed_mrt_raster(changed,indexed_mrt_layout(changed)); });
    };
    bad(0x8e,0x0fffffff,"unsupported_mrt_mask");
    bad(0x1c5,0,"unsupported_mrt_export");
    bad(0x3b7,0,"mrt_target_dimensions");
    bad(0x31c,0,"unsupported_dcc_capture");
    bad(0x318,0x1001,"tiled_alignment");
    bad(0x325,0x1f01,"unsupported_mrt_metadata");
    bad(0x334,cx[0x318],"mrt_target_alias");
    bad(0x1e7,0x40000000,"unsupported_blend");
    bad(0x205,0x243,"unsupported_raster_mode");
    bad(0x110,0x7fc00000,"unsupported_viewport");
    bad(0x95,0,"unsupported_scissor");
    bad(0x2f8,1,"unsupported_multisampling");
    bad(0x397,256,"unsupported_dcc_capture");
    bad(0x3af,256,"unsupported_dcc_capture");
    bad(0x3bf,0,"unsupported_dcc_capture");
    bad(0x2d5,0x20,"unsupported_vertex_routing");
    auto alias = step;
    alias.indices.base = layout.targets.back().keys.address;
    alias.indices.address = alias.indices.base + 6;
    reject("indexed_index_alias",[&]{ indexed_mrt_layout(alias); });
    auto sparse = context(3);
    sparse[0x8e] = sparse[0x8f] = 0xf0f;
    reject("unsupported_mrt_mask",[&]{ indexed_mrt_layout(draw(sparse)); });
    auto pair = context(2);
    pair[0x205]=0x242;
    pair[0x200]=2; // DB state belongs to the separate depth proof.
    const auto other = draw(pair);
    check(indexed_mrt_raster(other,indexed_mrt_layout(other)).cull_back);
}
