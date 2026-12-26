#include "../../experiments/gpu/indexed_attachment.hpp"
#include "../../experiments/gpu/indexed_execution.hpp"
#include "gpu/indexed_mesh_targets.hpp"

#include <cstring>
#include <map>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

namespace {
constexpr Address color = 0x12000010000, keys = 0x34000200000;
using Context = std::map<Word,Word>;

void check(bool ok) {
    if (!ok) throw std::runtime_error("indexed attachment mismatch");
}

Context target(Word info, Word width, Word height) {
    const bool dcc = info == 0x10008024 || info == 0x10040730;
    return {{0x318,Word(color >> 8)}, {0x390,Word(color >> 40)},
            {0x31b,0}, {0x31c,info}, {0x31d,0}, {0x31e,dcc ? 0x180028u : 0x48u},
            {0x3b0,((width-1) << 14) | (height-1)}, {0x3b8,dcc ? 0x4dc6c000u : 0x4dc00000u},
            {0x325,Word(keys >> 8)}, {0x3a8,Word(keys >> 40)}};
}

void append(SubmissionCapture& capture, const Context& cx, Address index) {
    std::vector<Word> pairs;
    for (auto [reg,value] : cx) pairs.insert(pairs.end(),{reg,value});
    const Word table = 0x20000 + Word(capture.resources.size())*0x100;
    Resource resource{table,std::vector<uint8_t>(pairs.size()*sizeof(Word))};
    std::memcpy(resource.bytes.data(),pairs.data(),resource.bytes.size());
    capture.resources.push_back(std::move(resource));
    auto& words = capture.commands.words;
    words.insert(words.end(),{
        0xc0039f00,table,0,0x80000000,Word(cx.size()),
        0xc0002f00,1,0xc0012600,Word(index),Word(index >> 32),0xc0001300,6,
        0xc0017a00,0x20000243,0x400,0xc0033500,6,0,6,0});
}

IndexedQueue reduce(const SubmissionCapture& capture) {
    std::vector<Snapshot> memory;
    for (const auto& resource : capture.resources) memory.push_back({resource.address,resource.bytes});
    return CommandReducer{}.reduce_indexed({capture.commands.words,memory},capture.commands.address);
}

IndexedDrawStep draw(const Context& cx, Address index = 0x40000) {
    SubmissionCapture capture{};
    capture.commands.address = 0x10000;
    append(capture,cx,index);
    const auto queue = reduce(capture);
    return std::get<IndexedDrawStep>(queue.steps.at(0));
}

void reject(const IndexedDrawStep& step, std::string_view reason, std::span<const Snapshot> memory = {}) {
    try { (void)indexed_attachment(step,memory); }
    catch (const Error& e) {
        check(e.offset == 15 && e.reason == reason);
        check(!same_indexed_attachment(step,step));
        return;
    }
    throw std::runtime_error("invalid indexed attachment accepted");
}

void dense() {
    const auto cx = target(0x40714,128,3);
    const auto rg = draw(cx);
    const auto layout = indexed_attachment(rg);
    check(layout.linear_rg16 && layout.width == 128 && layout.height == 3);
    check(layout.color.address == color && layout.color.bytes == 1536);
    check(!layout.keys.address && !layout.keys.bytes);
    check(same_indexed_attachment(rg,draw(cx,0x50000)));
    check(same_indexed_attachment(draw(cx,color-12),draw(cx,color+1536)));

    const auto bgra = draw(target(0x8828,128,3));
    const auto bytes = indexed_attachment(bgra);
    check(!bytes.linear_rg16 && bytes.color.address == color && bytes.color.bytes == 1536);
    check(!bytes.keys.address && !bytes.keys.bytes && !same_indexed_attachment(bgra,bgra));
    check(!same_indexed_attachment(rg,bgra) && !same_indexed_attachment(bgra,rg));
    check(!same_indexed_attachment(rg,draw(target(0x40714,64,6)))); // Same bytes, different pitch.
    check(!same_indexed_attachment(rg,draw(target(0x40714,128,4))));
    for (Word reg : {0x318u,0x390u}) {
        auto changed = cx;
        ++changed[reg];
        check(!same_indexed_attachment(rg,draw(changed)));
    }
    auto bad = cx;
    bad.erase(0x390);
    reject(draw(bad),"missing_linear_rg16_register");
    bad = cx;
    bad[0x3b8] = 0x4dc6c000;
    reject(draw(bad),"unsupported_linear_rg16_target");
    check(!same_indexed_attachment(rg,draw(bad)));
    bad = cx;
    bad[0x31e] ^= 1;
    reject(draw(bad),"unsupported_linear_rg16_target");
    reject(draw(target(0x40714,127,3)),"invalid_linear_data_extent");
    reject(draw(target(0x8828,127,3)),"invalid_linear_bgra_extent");
    reject(draw(cx,color-2),"indexed_index_alias");
    reject(draw(cx,color+1534),"indexed_index_alias");
}

void packed() {
    const auto cx = target(0x10008024,513,129);
    const auto step = draw(cx);
    const auto layout = indexed_attachment(step);
    check(!layout.linear_rg16 && layout.width == 513 && layout.height == 129);
    check(layout.color.address == color && layout.color.bytes == 5*2*65536);
    check(layout.keys.address == keys && layout.keys.bytes == 2*4096);
    check(!same_indexed_attachment(step,step));
    reject(draw(cx,keys-2),"indexed_index_alias");
    reject(draw(cx,color+layout.color.bytes-2),"indexed_index_alias");
    auto bad = cx;
    bad[0x325] = Word((color-256) >> 8);
    bad[0x3a8] = Word((color-256) >> 40);
    reject(draw(bad),"invalid_dcc_range");
    bad = cx;
    bad.erase(0x3a8);
    reject(draw(bad),"invalid_dcc_address");
    bad = cx;
    bad[0x31c] ^= 1;
    reject(draw(bad),"unsupported_packed_dcc_target");
}

void wide() {
    auto cx = target(0x10040730,256,256);
    cx[0x323] = cx[0x324] = 0;
    const auto step = draw(cx);
    const auto layout = indexed_attachment(step);
    check(!layout.linear_rg16 && layout.width == 256 && layout.height == 256);
    check(layout.color.address == color && layout.color.bytes == 8*65536);
    check(layout.keys.address == keys && layout.keys.bytes == 2048 && layout.rgba16_keys == 2048);
    check(!same_indexed_attachment(step,step));
    const std::array<uint8_t,4096> page{};
    std::array snapshots{Snapshot{keys,page}};
    const auto padded = indexed_attachment(step,snapshots);
    check(padded.keys.bytes == 4096 && padded.rgba16_keys == 2048);
    reject(draw(cx,keys+2048),"indexed_index_alias",snapshots);
    snapshots.front().data = std::span(page).first(2048);
    check(indexed_attachment(draw(cx,keys+2048),snapshots).keys.bytes == 2048);
    snapshots.front().data = std::span(page).first(2049);
    reject(step,"invalid_dcc_snapshot",snapshots);
    for (auto reg : {0x323u,0x324u}) {
        auto bad = cx;
        bad.erase(reg);
        reject(draw(bad),"unsupported_rgba16_dcc_target");
        bad[reg] = 1;
        reject(draw(bad),"unsupported_rgba16_dcc_target");
    }
    cx[0x31e] ^= 1;
    reject(draw(cx),"unsupported_dcc_capture");
}

void mesh_targets() {
    constexpr Word depth = 3, width = 65, height = 33;
    constexpr size_t bytes = 65536 * depth;
    Context cx{{0x2d5,0x2030},{0x1ff,70},{0x29b,2},{0x2ce,5},{0x2ab,7},
               {0x200,0},{0x203,0x10},{0x2f8,0},{0x8e,0xff},{0x8f,0xff},{0x1c5,0x44},
               {0x1e0,0x61010101},{0x1e1,0x20010001}};
    for (Word slot : {0u,1u}) {
        const Word stride = 15*slot;
        for (auto [reg,v] : target(0x10040730,width,height))
            cx[reg + (reg < 0x390 ? stride : slot)] = v;
        cx[0x318 + stride] += slot * (bytes >> 8);
        cx[0x325 + stride] += slot * (bytes >> 16);
        cx[0x31b + stride] = depth << 13; // Last slice clamped to depth.
        cx[0x3b8 + slot] = 0x4ec6c000 | (depth-1);
        cx[0x323 + stride] = cx[0x324 + stride] = 0;
    }
    auto step = [](const Context& state) {
        SubmissionCapture capture{};
        capture.commands.address = 0x10000;
        append(capture,state,0);
        auto& words = capture.commands.words;
        words.resize(5); // Preserve the CX table, supply mesh UC/SH and an automatic strip.
        const std::array<Word,4> uc{0x242,6,0x25b,(12u<<9) | 13};
        Resource table{0x30000,std::vector<uint8_t>(sizeof(uc))};
        std::memcpy(table.bytes.data(),uc.data(),sizeof(uc));
        capture.resources.push_back(std::move(table));
        words.insert(words.end(),{0xc0036400,0x30000,0,0x80000000,2,
            0xc0017600,0x8b,11u<<19,
             0xc0002f00,depth,0xc0017a00,0x20000243,0x400,0xc0012d00,4,2});
        return std::get<IndexedDrawStep>(reduce(capture).steps.front());
    };
    const std::vector<uint8_t> pixels(bytes), metadata(bytes/256);
    std::vector<Snapshot> memory{{color,pixels},{keys,metadata},
                                 {color+bytes,pixels},{keys+bytes/256,metadata}};
    const auto both = indexed_mesh_targets(step(cx),memory);
    check(both.width == width && both.height == height && both.depth == depth &&
          both.targets.size() == 2 && both.targets[0].additive && !both.targets[1].additive);
    for (size_t i=0; i<2; ++i) {
        const auto& t = both.targets[i];
        check(t.color.address == color+i*bytes && t.color.bytes == bytes && t.write_mask == 15 &&
              t.keys.address == keys+i*bytes/256 && t.keys.bytes == bytes/256);
    }
    auto single = cx;
    single[0x8e] = single[0x8f] = 15;
    single[0x1c5] = 4;
    check(indexed_mesh_targets(step(single),std::span(memory).first(2)).targets.size() == 1);
    auto denied = [&](const Context& state, std::string_view why) {
        const auto d = step(state);
        try { (void)indexed_mesh_targets(d,memory); }
        catch (const Error& e) {
            check(e.offset == d.indices.draw_offset && e.reason == why);
            return;
        }
        throw std::runtime_error("invalid mesh targets accepted");
    };
    auto changed = [&](Word reg, Word value) {
        auto bad = cx;
        bad.at(reg) = value;
        return bad;
    };
    denied(changed(0x8e,0xf0),"unsupported_mesh_color_mask");
    denied(changed(0x8f,0x7f),"unsupported_mesh_color_mask");
    denied(changed(0x1c5,4),"unsupported_mesh_color_mask");
    denied(changed(0x1e1,0x60010401),"unsupported_blend");
    denied(changed(0x3b1,cx.at(0x3b0)+1),"mesh_target_dimensions");
    denied(changed(0x3b9,cx.at(0x3b8)-1),"mesh_target_dimensions");
    denied(changed(0x32a,1),"unsupported_rgba16_volume");
    denied(changed(0x327,cx.at(0x318)),"mesh_target_alias");
    denied(changed(0x334,cx.at(0x325)),"mesh_target_alias");
    auto alias = changed(0x334,cx.at(0x318)+1);
    alias.at(0x3a9) = cx.at(0x390);
    denied(alias,"mesh_target_alias");
    memory.push_back({color+256,std::span(pixels).first(4)});
    denied(cx,"overlapping_snapshot");
    memory.pop_back();
    memory.back().data = std::span(pixels).first(bytes/256+1);
    denied(cx,"invalid_mesh_snapshot");
    memory.back().data = std::span(metadata).first(bytes/256-1);
    denied(cx,"missing_range");
}

enum class Boundary { adjacent, changed, event, acquire };

void grouping(Boundary boundary) {
    SubmissionCapture capture{};
    capture.commands.address = 0x10000;
    auto cx = target(0x40714,128,3);
    append(capture,cx,0x40000);
    auto& words = capture.commands.words;
    if (boundary == Boundary::event) words.insert(words.end(),{0xc0004600,0x407});
    if (boundary == Boundary::acquire)
        words.insert(words.end(),{0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0});
    if (boundary == Boundary::changed) cx[0x318] += 16;
    const auto second = words.size()+15;
    append(capture,cx,0x50000);
    capture.resources.push_back({0x40000,std::vector<uint8_t>(12)});
    capture.resources.push_back({0x50000,std::vector<uint8_t>(12)});
    capture.resources.push_back({color,std::vector<uint8_t>(1536)});
    capture.resources.push_back({color+4096,std::vector<uint8_t>(1536)});
    const auto original = capture;
    const auto queue = reduce(capture);
    size_t calls = 0, ordinal = 0;
    auto render = [&](std::span<const IndexedBatchItem> batch, std::span<const Snapshot> memory) {
        check(batch.size() == (boundary == Boundary::adjacent ? 2u : 1u));
        for (const auto& item : batch) {
            check(item.draw && item.segment == capture.commands.address && item.ordinal == ordinal && ordinal < 2);
            check(item.draw->indices.draw_offset == (ordinal ? second : 15));
            ++ordinal;
        }
        const auto before = resource_range(color,1536,memory);
        check(before.front() == calls);
        Resource write{color,{before.begin(),before.end()}};
        write.bytes.front() = uint8_t(++calls);
        return IndexedPassResult{{std::move(write)},1,2};
    };
    try {
        const auto result = execute_indexed_passes(capture,queue,render);
        check(boundary == Boundary::adjacent || boundary == Boundary::acquire);
        check(calls == (boundary == Boundary::adjacent ? 1u : 2u) && ordinal == 2);
        check(result.changed_pixels == std::vector<size_t>(calls,1));
        check(result.distinct_rgb == std::vector<size_t>(calls,2));
        check(result.writes.size() == 1 && result.writes.front().address == color &&
              result.writes.front().bytes.size() == 1536 && result.writes.front().bytes.front() == calls);
    } catch (const Error& e) {
        check(boundary == Boundary::changed || boundary == Boundary::event);
        check(std::string_view(e.reason) == "missing_indexed_acquire" && e.offset == second);
        check(calls == 1 && ordinal == 1);
    }
    check(capture == original);
}
}

int main() {
    dense();
    packed();
    wide();
    mesh_targets();
    for (auto boundary : {Boundary::adjacent,Boundary::changed,Boundary::event,Boundary::acquire})
        grouping(boundary);
}
