#include "../../experiments/gpu/indexed_attachment.hpp"
#include "../../experiments/gpu/indexed_execution.hpp"
#include "../../experiments/gpu/indexed_display.hpp"
#include "gpu/indexed_mesh_targets.hpp"
#include "gpu/indexed_raster.hpp"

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
    const bool dcc = info == 0x10008024 || info == 0x10040730 || info == 0x10040738 ||
                     info == 0x10040718 || info == 0x10008828 || info == 0x10008e28;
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

void plain_tiles() {
    for (Word info : {0x40730u,0x40738u,0x8828u}) {
        auto cx = target(info,129,65);
        cx[0x3b8] = 0x4dc6c000;
        const auto step = draw(cx);
        const auto t = indexed_attachment(step);
        const size_t blocks = info == 0x8828 ? 2 : info == 0x40730 ? 4 : 6;
        check(t.tiled_plain && !t.linear_rg16 && !t.linear_r8 && !t.packed_mip &&
              !t.keys.address && !t.keys.bytes && !t.rgba16_keys && t.width == 129 &&
              t.height == 65 && t.color.address == color && t.color.bytes == blocks*65536);
        reject(draw(cx,color + t.color.bytes - 8),"indexed_index_alias");
        cx[0x31b] = 1;
        reject(draw(cx),info == 0x8828 ? "unsupported_tiled_bgra_target" : "unsupported_plain_float_target");
    }
    check(!indexed_attachment(draw(target(0x8828,128,3))).tiled_plain);
    auto compressed = target(0x10040738,64,64);
    compressed[0x323] = compressed[0x324] = 0;
    check(!indexed_attachment(draw(compressed)).tiled_plain);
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

    const auto red = target(0x8004,512,512);
    const auto r8 = draw(red,color+512*512);
    const auto single = indexed_attachment(r8);
    check(single.linear_r8 && !single.linear_rg16 && !single.keys.bytes);
    check(single.color.address == color && single.color.bytes == 512*512);
    check(!same_indexed_attachment(r8,r8));
    reject(draw(red,color+512*512-2),"indexed_index_alias");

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

void display_tail() {
    constexpr Word screen = 0x50000, mask = 0x60000, earlier = 0x70000;
    SubmissionCapture input{};
    input.commands.address = 0x10000;
    auto offscreen = target(0x8828,128,128);
    offscreen[0x318] = earlier >> 8;
    offscreen[0x390] = 0;
    append(input,offscreen,0x40000);
    auto& w = input.commands.words;
    auto acquire = [&] { w.insert(w.end(),{0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0}); };
    w.insert(w.end(),{0xc0021018,1,0,0});
    acquire();
    w.insert(w.end(),{0xc0037600,0x207,64,1,1,0xc0017600,0x213,0x88,0xc0047600,0x240,mask,4u<<16,1024,0x14204,
                      0xc0031500,16,1,1,0x41});
    acquire();
    auto cx = target(0xa828,128,128);
    cx[0x318] = screen >> 8;
    cx[0x31f] = mask >> 8;
    cx[0x390] = cx[0x398] = cx[0x323] = cx[0x324] = 0;
    cx[0x3b8] = 0x4dc6c000;
    append(input,cx,0x40000);
    acquire();
    w.insert(w.end(),{0xc0021018,1,0,0,0xc004105c,1,0,1,17,0,
                      0xc0064900,0x528,0x42000000,0x90000,0,9,0,0});
    input.resources.push_back({earlier,std::vector<uint8_t>(65536)});
    input.resources.push_back({screen,std::vector<uint8_t>(65536,3)});
    input.resources.push_back({mask,std::vector<uint8_t>(4096,0xff)});
    input.resources.push_back({0x40000,std::vector<uint8_t>(12)});
    input.resources.push_back({0x90000,std::vector<uint8_t>(8)});
    const auto original = input;
    std::vector<Snapshot> snapshots;
    for (auto& r : input.resources) snapshots.push_back({r.address,r.bytes});
    auto plan = plan_indexed_segments({w,snapshots},input.commands.address,IndexedTailPolicy::uma);
    check(plan.wait && plan.repeated_wait && plan.draws == 2);
    const auto split = plan.wait->offset;
    enum class Fault { none, early, read, wrong_mask, other_slot, redirected };
    auto run = [&](Fault fault) {
        unsigned calls=0;
        const bool guarded = !plan.overlay_waits.empty();
        auto render = [&](auto batch,auto memory) -> IndexedPassResult {
            if (guarded && (calls==3 || calls==4)) {
                const bool intermediate = calls++==3;
                check(batch.size()==1 && batch.front().segment==plan.segments.back().address &&
                      batch.front().ordinal==(intermediate ? 2u : 3u));
                auto surface = indexed_target(*batch.front().draw,memory);
                check(resource_range(mask,4096,memory)[0]==0xff);
                if (intermediate) {
                    check(surface.address==earlier && surface.linear.front()==9 && !surface.key_bytes);
                    if (fault==Fault::redirected)
                        return {{{screen,std::vector<uint8_t>(65536,11)}},1,1};
                    surface.linear.front()=11;
                } else {
                    check(surface.address==screen && surface.linear.front()==17 &&
                          resource_range(earlier,4,memory)[0]==11);
                    surface.linear.front()=23;
                }
                return {indexed_writeback(surface,surface.linear),1,1};
            }
            if (calls==(guarded ? 5u : 3u)) {
                ++calls;
                check(batch.size()==3);
                for (size_t i=0;i<batch.size();++i)
                    check(batch[i].segment==plan.segments.back().address && batch[i].ordinal==i+(guarded ? 4 : 2));
                auto surface = indexed_target(*batch.front().draw,memory);
                check(surface.address==screen && surface.linear.front()==(guarded ? 23 : 17) &&
                      resource_range(mask,4096,memory)[0]==0xff);
                surface.linear.front()=29;
                return {indexed_writeback(surface,surface.linear),3,3};
            }
            check(batch.size()==1);
            if (calls++==0) {
                check(find_resource_range(screen,4,memory).empty() && find_resource_range(mask,4,memory).empty());
                return {{{fault==Fault::early ? screen : earlier,std::vector<uint8_t>(65536,9)}},1,1};
            }
            check(calls==3 && resource_range(earlier,4,memory)[0]==9);
            auto surface = indexed_target(*batch.front().draw,memory);
            check(surface.address==screen && !surface.linear.front());
            check(batch.front().segment==plan.segments.back().address && batch.front().ordinal==1);
            surface.linear.front()=17;
            auto writes = indexed_writeback(surface,surface.linear);
            if (fault==Fault::wrong_mask) writes.back().bytes.back()=0;
            return {std::move(writes),2,2};
        };
        IndexedGridRenderer dispatch = [&](const GridStep& grid,auto,auto memory,auto&,IndexedGridProof& proof) {
            check(calls++==1 && find_resource_range(screen,4,memory).empty());
            check(resource_range(mask,4096,memory)[0]==0xff);
            proof.offset=grid.offset;
            proof.accesses.push_back({{mask,4u<<16,1024,0x14204},fault==Fault::read,true});
            return std::vector<Resource>{{mask,std::vector<uint8_t>(4096)}};
        };
        auto out = execute_indexed_passes(input,plan.segments.front().queue,render,&plan,dispatch,
                                          fault==Fault::other_slot ? earlier : screen);
        const bool overlays = plan.draws>2;
        check(calls==(guarded ? 6u : overlays ? 4u : 3u) && out.grids==1 && out.writes.size()==3 && out.proofs.size()==1);
        check(out.writes[0].address==earlier && out.writes[0].bytes.front()==(guarded ? 11 : 9));
        check(out.proofs.front().segment==plan.segments.back().address);
        check(out.writes[1].address==mask && out.writes[1].bytes.front()==0xff &&
              out.writes[2].address==screen && out.writes[2].bytes.front()==(overlays ? 29 : 17));
    };
    run(Fault::none);
    for (auto [fault,reason] : {std::pair{Fault::early,"indexed_write_extent_mismatch"},
                               {Fault::read,"invalid_indexed_cmask_write"},
                               {Fault::wrong_mask,"invalid_indexed_display_outputs"},
                               {Fault::other_slot,"indexed_display_mismatch"}}) {
        try { run(fault); check(false); }
        catch (const Error& e) { check(std::string_view(e.reason)==reason); }
    }
    auto reject_tail = [&] {
        try { run(Fault::none); check(false); }
        catch (const Error& e) { check(std::string_view(e.reason)=="invalid_indexed_display_tail"); }
    };
    plan.repeated_wait->index = 1;
    reject_tail();
    plan.repeated_wait->index = 0;
    input.resources.push_back({mask+4,std::vector<uint8_t>(4)});
    reject_tail();
    input.resources.pop_back();
    std::get<IndexedDrawStep>(plan.segments.front().queue.steps.front()).indices.address = screen+64;
    reject_tail();
    check(input==original);

    // Growth before the first wait. The terminal child clears CMASK and
    // renders the scene, then reloads that result for one overlay batch.
    constexpr Word child=0xa0000, predicate=0xb0000;
    const std::vector<Word> suffix(w.begin()+plan.flip->offset,w.end());
    auto guard = [&](Word address) {
        w.insert(w.end(),{0xc0022000,0x31100,address,0,0xc0023f01,0xc0000,0,0x0f200003,
                          0xc0022000,0x1100,0,0});
        input.resources.push_back({address,std::vector<uint8_t>(8)});
    };
    auto finish_chain = [&] {
        acquire();
        for (int i=0;i<3;++i) append(input,cx,0x40000);
        guard(predicate);
        w.insert(w.end(),suffix.begin(),suffix.end());
        const Word count = Word(w.size()-split);
        Resource commands{child,std::vector<uint8_t>(count*4)};
        std::memcpy(commands.bytes.data(),w.data()+split,commands.bytes.size());
        input.resources.push_back(std::move(commands));
        w.resize(split);
        w.insert(w.end(),{0xc00c3f00,1,0,0,0,0,0,0,child,0,count,0,0,0,0xffffffff});
        snapshots.clear();
        for (auto& r : input.resources) snapshots.push_back({r.address,r.bytes});
        plan = plan_indexed_segments({w,snapshots},input.commands.address,IndexedTailPolicy::uma);
    };
    w.resize(plan.flip->offset);
    finish_chain();
    check(plan.draws==5 && plan.segments.size()==2 && plan.wait->offset==split+14);
    const auto chained = input;
    run(Fault::none);
    --plan.wait->offset;
    reject_tail();
    ++plan.wait->offset;
    std::get<IndexedDrawStep>(plan.segments.front().queue.steps.front()).indices.address=mask;
    reject_tail();
    std::get<IndexedDrawStep>(plan.segments.front().queue.steps.front()).indices.address=0x40000;
    auto& steps=plan.segments.back().queue.steps;
    auto& overlay=std::get<IndexedDrawStep>(steps[steps.size()-2]);
    overlay.indices.address=screen;
    reject_tail();
    overlay.indices.address=0x40000;
    overlay.registers=std::get<IndexedDrawStep>(plan.segments.front().queue.steps.front()).registers;
    reject_tail();
    check(input==chained);

    // A false metadata guard opens an intermediate phase. The linear
    // pass and display blend each reload their own latest acquired version.
    input=original;
    w.resize(w.size()-suffix.size());
    acquire();
    guard(predicate+16);
    acquire();
    const auto middle = w.size()-split+15;
    append(input,offscreen,0x40000);
    acquire();
    append(input,cx,0x40000);
    w.insert(w.end(),{0xc0064900,0x6000528,0x60000000,0x90008,0,0,0,0});
    input.resources.push_back({0x90008,std::vector<uint8_t>(8)});
    const auto third = w.size()+14;
    w.insert(w.end(),{0xc0021018,1,0,0});
    finish_chain();
    check(plan.draws==7 && plan.segments.size()==2 && plan.guard_inputs.size()==2 &&
          plan.before_flip && plan.before_flip->predicate==predicate && !plan.display_metadata &&
          plan.overlay_waits.size()==1 && plan.overlay_waits.front().offset==third);
    const auto& terminal = plan.segments.back();
    check(std::ranges::any_of(terminal.queue.steps,[&](const auto& step) {
        const auto* sync=std::get_if<SyncStep>(&step);
        return sync && sync->timestamp && sync->address==0x90008 &&
               terminal.offset+sync->offset+sync->length==third;
    }));
    OfflineDisplay registration{1,128,128,{screen,0xd0000},0,0,0};
    check(indexed_display_address(input,plan,registration)==screen);
    registration.addresses[1]=earlier;
    try { (void)indexed_display_address(input,plan,registration); check(false); }
    catch (const Error& e) { check(std::string_view(e.reason)=="indexed_display_alias"); }
    const auto guarded_input=input;
    run(Fault::none);
    try { run(Fault::redirected); check(false); }
    catch (const Error& e) { check(std::string_view(e.reason)=="invalid_intermediate_outputs"); }
    plan.overlay_waits.front().index=1;
    reject_tail();
    plan.overlay_waits.front().index=0;
    IndexedDrawStep* linear=nullptr;
    for (auto& step : plan.segments.back().queue.steps)
        if (auto* d=std::get_if<IndexedDrawStep>(&step); d && d->indices.draw_offset==middle) linear=d;
    check(linear && indexed_attachment(*linear).color.address==earlier);
    for (Word reserved : {screen,mask}) {
        auto alias=offscreen;
        alias[0x318]=reserved>>8;
        linear->registers=draw(alias).registers;
        reject_tail();
    }
    check(input==guarded_input);
}

void bgra_dcc() {
    constexpr Word unorm = 0x10008828, srgb = 0x10008e28;
    const std::vector<uint8_t> pixels(2*65536,0xad), metadata(4096,0x20);
    const std::array memory{Snapshot{color,pixels},Snapshot{keys,metadata}};
    for (Word info : {unorm,srgb}) {
        auto cx = target(info,129,2);
        cx[0x323] = 0x44332211;
        cx[0x324] = 0;
        const auto step = draw(cx);
        const auto a = indexed_attachment(step,memory);
        const auto surface = indexed_target(step,memory);
        check(surface.format == (info == unorm ? IndexedSurfaceFormat::bgra8_unorm :
                                                 IndexedSurfaceFormat::bgra8_srgb));
        check(a.width == 129 && a.height == 2 && a.width == surface.width && a.height == surface.height &&
              a.color.address == color && a.color.address == surface.address &&
              a.color.bytes == pixels.size() && a.color.bytes == surface.bytes &&
              a.keys.address == keys && a.keys.address == surface.key_address &&
              a.keys.bytes == metadata.size() && a.keys.bytes == surface.key_bytes);
        // This renderer requires a separate acquire even for identical BGRA DCC draws.
        check(!same_indexed_attachment(step,step));
        check(!same_indexed_attachment(step,draw(cx,0x50000)));
        auto changed = [&](Word reg, Word value) {
            auto other = cx;
            other[reg] = value;
            return draw(other);
        };
        check(!same_indexed_attachment(step,changed(0x31c,info == unorm ? srgb : unorm)));
        reject(changed(0x31e,0x48),"unsupported_dcc_capture");
        reject(draw(cx,color+a.color.bytes-2),"indexed_index_alias");
        reject(draw(cx,keys+a.keys.bytes-2),"indexed_index_alias");

        // Change one channel in the second tile after resolving a register clear.
        auto linear = surface.linear;
        check(linear.size() == 129*2*4 && linear[0] == 0x11 && linear[128*4+2] == 0x33);
        linear[128*4+2] = 0x72;
        const auto writes = indexed_writeback(surface,linear);
        check(writes.size() == 2 && writes[0].address == a.color.address &&
              writes[0].bytes.size() == a.color.bytes && writes[0].bytes[65536+2] == 0x72 &&
              writes[1].address == a.keys.address && writes[1].bytes == std::vector<uint8_t>(a.keys.bytes,0xff));
        const std::array after{Snapshot{color,writes[0].bytes},Snapshot{keys,writes[1].bytes}};
        check(indexed_target(step,after).linear == linear);
    }
}

void packed() {
    const auto single = target(0x10040718,513,129);
    const auto shape = indexed_attachment(draw(single));
    check(!shape.packed_mip && shape.width == 513 && shape.height == 129 &&
          shape.color.bytes == 10*65536 && shape.keys.bytes == 8192 && shape.rgba16_keys == 8192);
    reject(draw(single,color+shape.color.bytes-2),"indexed_index_alias");
    reject(draw(single,keys+shape.keys.bytes-2),"indexed_index_alias");
    auto mip = target(0x10040718,256,256);
    mip[0x3b0] |= 8u<<28;
    const auto plane = indexed_attachment(draw(mip));
    check(plane.packed_mip && !plane.rgba16_keys && plane.color.address == color &&
          plane.color.bytes == 6*65536 && plane.keys.address == keys && plane.keys.bytes == 1536);
    reject(draw(mip,color+65536),"indexed_index_alias");
    reject(draw(mip,keys+1534),"indexed_index_alias");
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
    auto full = target(0x10040738,1024,1024);
    full[0x323] = full[0x324] = 0;
    const auto single = indexed_attachment(draw(full));
    check(single.color.address == color && single.color.bytes == 16*1024*1024 &&
          single.keys.address == keys && single.keys.bytes == 65536 && single.rgba16_keys == 65536);
    reject(draw(full,keys+65536-2),"indexed_index_alias");
    full[0x324] = 1;
    reject(draw(full),"unsupported_rgba32_dcc_target");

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
    const auto bits = [](float value) { return std::bit_cast<Word>(value); };
    constexpr Word corner = width | (height << 16);
    Context cx{{0x2d5,0x2030},{0x1ff,70},{0x29b,2},{0x2ce,5},{0x2ab,7},
               {0x200,0},{0x203,0x10},{0x2f8,0},{0x8e,0xff},{0x8f,0xff},{0x1c5,0x44},
               {0xc,0},{0xd,corner},{0x94,0},{0x95,corner},{0xb4,0},{0xb5,0},
               {0x10f,bits(width/2.f)},{0x110,bits(width/2.f)},
               {0x111,bits(-float(height)/2.f)},{0x112,bits(height/2.f)},
               {0x113,bits(1)},{0x114,0},{0x204,0x01080000},{0x205,0x240},
               {0x207,(1u<<18)|(1u<<21)|(1u<<24)},{0x292,2},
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
    auto mesh_capture = [](const Context& state) {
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
        return capture;
    };
    auto step = [&](const Context& state) {
        return std::get<IndexedDrawStep>(reduce(mesh_capture(state)).steps.front());
    };
    const std::vector<uint8_t> pixels(bytes), metadata(bytes/256);
    std::vector<Snapshot> memory{{color,pixels},{keys,metadata},
                                 {color+bytes,pixels},{keys+bytes/256,metadata}};
    {
        // Indexed triangle lists use the same layered MRT and mesh raster
        // checks as the automatic strip, with a real input index interval.
        auto indexed = mesh_capture(cx);
        const Word list = 4;
        std::memcpy(indexed.resources[1].bytes.data()+4,&list,sizeof(list));
        auto& w = indexed.commands.words;
        w.resize(w.size()-8);
        w.insert(w.end(),{0xc0002f00,1,0xc0012600,0x100000,0,0xc0001300,18,
                          0xc0017a00,0x20000243,0x400,0xc0033500,18,0,18,0});
        auto draw = std::get<IndexedDrawStep>(reduce(indexed).steps.front());
        check(indexed_mesh_route(draw) && !indexed_dual_route(draw) &&
              indexed_mesh_targets(draw,memory).targets.size()==2 &&
              indexed_mesh_raster(draw,width,height).write_mask==15);
        for (auto alias : {color,keys+bytes/256}) {
            draw.indices.address = draw.indices.base = alias;
            try { (void)indexed_mesh_layout(draw); check(false); }
            catch (const Error& e) { check(std::string_view(e.reason)=="indexed_index_alias"); }
        }
    }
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
    {
        check(indexed_mesh_pixel_layer(step(cx),true));
        check(!indexed_mesh_pixel_layer(step(cx),false));
        auto disabled = single;
        disabled[0x207] &= ~(1u << 18);
        check(!indexed_mesh_pixel_layer(step(disabled),true));
        auto flat = single;
        flat[0x3b8] = 0x4ec6c000;
        flat[0x31b] = 0;
        check(!indexed_mesh_pixel_layer(step(flat),true));
        auto missing = single;
        missing.erase(0x207);
        const auto d = step(missing);
        check(!indexed_mesh_pixel_layer(d,false));
        try {
            (void)indexed_mesh_pixel_layer(d,true);
            throw std::runtime_error("accepted missing layer export control");
        } catch (const Error& e) {
            check(std::string_view(e.reason)=="missing_indexed_register" &&
                  e.offset==d.indices.draw_offset && e.address==0xa207 && e.bytes==4);
        }
    }
    {
        // Same layer export and addresses as FP16, different physical format.
        auto packed = single;
        packed[0x31c] = 0x10008024;
        packed[0x1e0] = 0x20010001;
        const auto d = step(packed);
        check(indexed_mesh_pixel_layer(d,true) && !indexed_mesh_pixel_layer(d,false));
        check(!same_indexed_attachment(step(single),d) && same_indexed_attachment(d,d));
        std::vector<uint8_t> raw(bytes,0xad), meta(bytes/256);
        const std::array planes{Snapshot{color,raw},Snapshot{keys,meta}};
        const auto layout = indexed_mesh_targets(d,planes);
        check(layout.packed && layout.pixel_bytes()==4 && layout.targets.size()==1 &&
              layout.depth==depth && !layout.targets[0].additive);
        const auto v = indexed_packed_volume_planes(color,keys,width,height,depth);
        raw[bytes-253] = 0x18;
        for (Word z=0; z<depth; ++z) raw[v.offset(0,0,z)] = uint8_t(7+z);
        for (auto key : {0,0x40,0x80,0xc0,0x10,0xff}) {
            std::ranges::fill(meta,key);
            auto linear = indexed_mesh_linear(layout,0,planes);
            check(linear.size()==size_t(width)*height*depth*4);
            Word clear = (key&0x80 ? 0x3fffffffu : 0) | (key&0x40 ? 0xc0000000u : 0);
            for (Word z=0; z<depth; ++z) {
                auto* row = linear.data()+size_t(z)*width*height*4;
                if (key==0x10 || key==0xff) check(row[0]==7+z && row[1]==0xad);
                else check(!std::memcmp(row,&clear,4));
                row[0] = uint8_t(17+z);
            }
            const auto writes = indexed_mesh_writeback(layout,0,planes,linear);
            check(writes.size()==2 && writes[0].address==color && writes[0].bytes.size()==bytes &&
                  writes[1].address==keys && writes[1].bytes==std::vector<uint8_t>(bytes/256,0xff));
            const std::array after{Snapshot{color,writes[0].bytes},Snapshot{keys,writes[1].bytes}};
            check(indexed_packed_volume_linear(v,after)==linear);
            // Last block is inactive padding in every 65x33 slice.
            if (key==0x10 || key==0xff) check(writes[0].bytes.back()==(key==0x10 ? 0x18 : 0xad));
            else check(!std::memcmp(writes[0].bytes.data()+bytes-4,&clear,4));
        }
        auto rejects = [](const char* reason,auto call) {
            try { call(); } catch (const Error& e) { check(std::string_view(e.reason)==reason); return; }
            throw std::runtime_error("accepted invalid packed volume");
        };
        meta.front() = 0x10;
        rejects("mixed_dcc_keys",[&]{ indexed_mesh_linear(layout,0,planes); });
        std::ranges::fill(meta,0x20);
        rejects("unsupported_dcc_key",[&]{ indexed_mesh_linear(layout,0,planes); });
        rejects("invalid_guest_surface_write_extent",[&]{ indexed_mesh_writeback(layout,0,planes,raw); });
        packed[0x1e0] = 0x61010101;
        rejects("unsupported_blend",[&]{ indexed_mesh_layout(step(packed)); });
        packed[0x8e]=packed[0x8f]=0xff;
        packed[0x1c5]=0x44;
        rejects("unsupported_mesh_color_mask",[&]{ indexed_mesh_layout(step(packed)); });
    }
    const auto raster = indexed_mesh_raster(step(single),width,height);
    check(raster.raster.x == 0 && raster.raster.y == 0 &&
          raster.raster.width == width && raster.raster.height == height &&
          raster.raster.scissor_width == width && raster.raster.scissor_height == height &&
          !raster.cull_back && !raster.front_clockwise && raster.write_mask == 15 &&
          raster.raster.blend_equations && raster.raster.blend_equations->enabled);
    auto clipped = cx;
    clipped[0x205] |= 6;
    clipped[0x81] = 0x80020003;
    clipped[0x91] = 0x001e003a;
    clipped[0x1e0] = 0x20010001;
    const auto mrt = indexed_mesh_raster(step(clipped),width,height);
    check(mrt.cull_back && mrt.front_clockwise && mrt.raster.left == 3 && mrt.raster.top == 2 &&
          mrt.raster.scissor_width == 55 && mrt.raster.scissor_height == 28 &&
          mrt.raster.blend_equations && !mrt.raster.blend_equations->enabled);
    try {
        (void)indexed_raster(step(single),width,height);
        throw std::runtime_error("legacy raster accepted a mesh draw");
    } catch (const Error& e) { check(std::string_view(e.reason) == "unsupported_indexed_mesh_route"); }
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
    check(same_indexed_attachment(step(cx),step(clipped)));
    check(!same_indexed_attachment(step(cx),step(single)));
    check(!same_indexed_attachment(step(cx),step(changed(0x334,cx.at(0x334)+1))));
    check(!same_indexed_attachment(step(cx),step(changed(0x327,cx.at(0x327)+256))));

    // Disjoint planes, two consecutive mesh draws and a global acquire.
    // The next batch must observe all layers and both metadata planes.
    auto capture = mesh_capture(cx);
    auto& commands = capture.commands.words;
    const std::vector<Word> packet(commands.end()-8,commands.end());
    commands.insert(commands.end(),packet.begin(),packet.end());
    commands.insert(commands.end(),{0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0});
    commands.insert(commands.end(),packet.begin(),packet.end());
    for (auto r : memory) capture.resources.push_back({r.address,{r.data.begin(),r.data.end()}});
    auto& raw = capture.resources[2].bytes;
    auto& codes = capture.resources[3].bytes;
    std::ranges::fill(raw,0x55);
    std::ranges::fill(codes,0xff);
    std::ranges::fill(capture.resources.back().bytes,0xc0);
    const auto queue = reduce(capture);
    const auto original = capture;
    size_t calls = 0;
    auto render = [&](auto batch, auto current) {
        check(batch.size() == (calls ? 1 : 2));
        IndexedPassResult pass;
        for (size_t slot=0; slot<2; ++slot) {
            auto linear = indexed_mesh_linear(both,slot,current);
            check(linear.size() == size_t(depth)*height*width*8);
            const auto index = size_t(width)*height*8; // First texel of slice one.
            if (!calls) check(linear[index+1] == (slot ? 0x3c : 0x55));
            else check(linear[index+1] == slot+1);
            linear[index+1] = uint8_t(slot+calls+1);
            auto outputs = indexed_mesh_writeback(both,slot,current,linear);
            check(outputs.size() == 2 && outputs[0].bytes[65536+2048+1] == linear[index+1]);
            check(outputs[0].bytes.back() == (slot ? 0x3c : 0x55)); // Tile padding
            check(std::ranges::all_of(outputs[1].bytes,[](auto b) { return b == 0xff; }));
            for (auto& r : outputs) pass.writes.push_back(std::move(r));
        }
        ++calls;
        return pass;
    };
    const auto out = execute_indexed_passes(capture,queue,render);
    check(calls == 2 && out.writes.size() == 4 && capture == original);
    auto reject_output = [&](auto mutate, std::string_view reason) {
        calls = 0;
        try {
            (void)execute_indexed_passes(capture,queue,[&](auto batch, auto current) {
                auto pass = render(batch,current);
                mutate(pass.writes);
                return pass;
            });
        } catch (const Error& e) {
            check(e.reason == reason && calls == 1 && capture == original);
            return;
        }
        throw std::runtime_error("invalid mesh write accepted");
    };
    reject_output([](auto& writes) { writes.pop_back(); },"invalid_mesh_outputs");
    reject_output([](auto& writes) { writes.back().bytes[0] = 0; },"invalid_mesh_keys");
    reject_output([](auto& writes) { writes[2].address = color; },"invalid_mesh_outputs");
    std::vector<Snapshot> resources{{color,raw},{keys,codes}};
    std::ranges::fill(codes,0x10);
    raw[0] = 0x42;
    const auto expanded = indexed_mesh_linear(both,0,resources);
    check(expanded[8] == 0x42 && expanded[8*64] == 0x55);
    auto invalid_write = [&](auto data, std::string_view why) {
        try { (void)indexed_mesh_writeback(both,0,resources,data); }
        catch (const Error& e) { check(e.reason == why); return; }
        throw std::runtime_error("invalid mesh readback accepted");
    };
    invalid_write(std::span(expanded).first(8),"invalid_guest_surface_write_extent");
    codes.back() = 0xff;
    invalid_write(std::span(expanded),"mixed_dcc_keys");
    std::ranges::fill(codes,0x11);
    invalid_write(std::span(expanded),"unsupported_dcc_key");
    auto deny_raster = [&](Word reg, Word value, std::string_view why) {
        const auto d = step(changed(reg,value));
        try { (void)indexed_mesh_raster(d,width,height); }
        catch (const Error& e) {
            check(e.reason == why && e.offset == d.indices.draw_offset);
            return;
        }
        throw std::runtime_error("invalid mesh raster accepted");
    };
    deny_raster(0x207,0,"unsupported_clip_control");
    deny_raster(0x207,cx.at(0x207)|(1u<<19),"unsupported_clip_control");
    deny_raster(0x207,cx.at(0x207)|1,"unsupported_clip_control");
    deny_raster(0x205,0x241,"unsupported_raster_mode");
    deny_raster(0x10f,0x7fc00000,"unsupported_viewport");
    deny_raster(0x94,corner,"unsupported_scissor");
    deny_raster(0x2d5,0x2010,"unsupported_indexed_mesh_route");
    deny_raster(0x29b,1,"unsupported_topology");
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

void dual_targets() {
    auto cx = target(0x10040738,64,64);
    cx[0x323] = cx[0x324] = 0;
    for (auto [reg,value] : target(0x10040730,64,64))
        cx[reg + (reg >= 0x390 ? 1 : 15)] = value;
    cx[0x332] = cx[0x333] = 0;
    cx[0x327] += 256;
    cx[0x334] += 16;
    cx[0x8e] = cx[0x8f] = 0xff;
    cx[0x1c5] = 0x49;
    auto first = draw(cx);
    const auto layout = indexed_dual_layout(first);
    check(layout[0].color.address == color && layout[1].color.address == color+65536);
    check(layout[0].keys.address == keys && layout[1].keys.address == keys+4096);
    check(same_indexed_attachment(first,first));
    auto changed = [&](Word reg,Word value) {
        auto other = cx;
        other[reg] = value;
        return draw(other);
    };
    check(!same_indexed_attachment(first,changed(0x334,cx[0x334]+16)));
    auto reject = [&](auto step,std::string_view reason) {
        try { (void)indexed_dual_layout(step); }
        catch (const Error& e) { check(e.reason == reason); return; }
        throw std::runtime_error("accepted invalid dual targets");
    };
    check(indexed_dual_route(first));
    check(!indexed_dual_route(changed(0x8e,15)));
    check(indexed_dual_route(changed(0x8e,0x1f)));
    reject(changed(0x8e,0x1f),"unsupported_dual_targets");
    reject(changed(0x8e,15),"unsupported_dual_targets");
    reject(changed(0x8f,15),"unsupported_dual_targets");
    reject(changed(0x1c5,0x44),"unsupported_dual_targets");
    reject(changed(0x32b,0x10040738),"unsupported_dual_targets");
    reject(changed(0x3b1,cx[0x3b1]+1),"dual_target_dimensions");
    reject(changed(0x334,cx[0x325]),"dual_target_alias");
    reject(changed(0x327,cx[0x318]),"dual_target_alias");
    reject(draw(cx,color+65536),"indexed_index_alias");

    SubmissionCapture capture{};
    capture.commands.address = 0x10000;
    append(capture,cx,0x40000);
    append(capture,cx,0x40000);
    capture.resources.push_back({0x40000,std::vector<uint8_t>(12)});
    std::vector<Resource> outputs;
    for (const auto& t : layout) {
        check(t.color.bytes == 65536 && t.rgba16_keys == 256);
        capture.resources.push_back({t.color.address,std::vector<uint8_t>(65536)});
        capture.resources.push_back({t.keys.address,std::vector<uint8_t>(4096,0x55)});
        outputs.push_back({t.color.address,std::vector<uint8_t>(65536,7)});
        outputs.push_back(capture.resources.back());
        std::fill_n(outputs.back().bytes.begin(),256,0xff);
    }
    const auto original = capture;
    const auto queue = reduce(capture);
    size_t calls = 0;
    auto run = [&](const auto& writes,const IndexedSegments* plan = nullptr) {
        return execute_indexed_passes(capture,queue,[&](auto batch, auto) {
            ++calls;
            check(batch.size() == 2);
            return IndexedPassResult{writes};
        },plan);
    };
    check(run(outputs).writes == outputs && calls == 1);
    auto reject_output = [&](auto writes,std::string_view reason,const IndexedSegments* plan = nullptr) {
        calls = 0;
        try { (void)run(writes,plan); }
        catch (const Error& e) {
            check(e.reason == reason && calls == (plan ? 0u : 1u) && capture == original);
            return;
        }
        throw std::runtime_error("invalid dual output accepted");
    };
    IndexedSegments plan;
    plan.guard_inputs.push_back({keys+4096+256,4});
    reject_output(outputs,"indexed_guard_alias",&plan);
    auto bad = outputs;
    bad.back().bytes[256] ^= 1;
    reject_output(bad,"invalid_dual_keys");
    bad = outputs;
    bad.back().bytes[0] = 0;
    reject_output(bad,"invalid_dual_keys");
    bad.pop_back();
    reject_output(bad,"invalid_dual_outputs");
    bad.push_back(outputs.front());
    reject_output(bad,"invalid_dual_outputs");
}

Context geometry_context() {
    constexpr Word half = 0x42000000; // 32.0f
    Context cx{{0xc,0},{0xd,0x400040},{0x94,0},{0x95,0x400040},{0xb4,0},{0xb5,0x3f800000},
               {0x10f,half},{0x110,half},{0x111,half|0x80000000},{0x112,half},
               {0x113,0x3f800000},{0x114,0},{0x204,0x1080000},{0x205,0x245},{0x207,0},
               {0x292,2},{0x2d5,0x02002000},{0x2f8,0},{0x8e,0xfff},{0x8f,0xfff},{0x1c5,0x444},
               {0,0},{2,0},{7,0x3f003f},{0x200,7},{0x10b,0x30},{0x10c,0xff0000},{0x10,0x20000183},{0x11,0x20000181},
               {0x12,0x1000},{0x14,0x1000},{0x13,0x2000},{0x15,0x2000},{5,0x3000},{0xb,0}};
    for (Word high=0x1a; high<=0x1e; ++high) cx[high]=0;
    for (Word slot=0;slot<3;++slot) {
        const auto offset = 15*slot;
        for (auto [reg,value] : target(0x10008024,64,64))
            cx[reg+(reg>=0x390 ? slot : offset)] = value;
        cx[0x318+offset] += slot*256;
        cx[0x325+offset] += slot*16;
        cx[0x31c+offset] = 0x10008828;
        cx[0x323+offset] = cx[0x324+offset] = cx[0x1e0+slot] = 0;
    }
    return cx;
}

void stencil_continuation() {
    auto cx = geometry_context();
    for (auto [reg,value] : target(0x10040730,64,64)) cx[reg] = value;
    cx[0x8e] = 15;
    cx[0x8f] = 0xffff;
    cx[0x1c5] = 0x4444;
    cx[0x1e0] = 0x65000101;
    cx[0x200] = 0x763;
    cx[0x203] = 0x10;
    cx[0x205] = 0x240;
    cx[0x10] = 0xa0000183;
    cx[0x10c] = 0x01f0ff80;

    SubmissionCapture capture{};
    capture.commands.address = 0x10000;
    capture.commands.words = {0xc0036400,0x30000,0,0x80000000,1};
    capture.resources.push_back({0x30000,{0x42,2,0,0,4,0,0,0}});
    auto add = [&](const Context& changes, Word table) {
        const auto at = capture.commands.words.size();
        append(capture,changes,0x40000);
        capture.resources.back().address = capture.commands.words[at+1] = table;
    };
    add(cx,0x20000);
    add({{0x200,0},{0x205,0x242},{0x8e,7}},0x21000);
    add({{0x200,0x763},{0x205,0x240},{0x8e,15}},0x22000);
    const auto queue = reduce(capture);
    const auto& post = std::get<IndexedDrawStep>(queue.steps.at(0));
    const auto& plain = std::get<IndexedDrawStep>(queue.steps.at(1));
    check(indexed_stencil_continuation(post,plain) && indexed_stencil_continuation(plain,post));
    check(!same_indexed_attachment(post,plain) && !indexed_stencil_continuation(post,post));
    auto reject_change = [&](Word reg) {
        auto changed = cx;
        changed[0x200] = 0;
        changed[0x8e] = 7;
        changed[reg] += reg >= 0x390 ? 1 : 256;
        auto other = draw(changed);
        check(!indexed_stencil_continuation(post,other) && !indexed_stencil_continuation(other,post));
    };
    for (Word reg : {0x12,0x13,0x5,0x318,0x325,0x390,0x3a8}) reject_change(reg);
    auto query = plain;
    query.occlusion_address = 0x90000;
    check(!indexed_stencil_continuation(post,query));

    const auto db = indexed_post_depth_layout(post);
    const auto cb = indexed_attachment(post);
    capture.resources.push_back({0x40000,std::vector<uint8_t>(12)});
    for (auto range : {cb.color,cb.keys,db.depth,db.stencil,db.htile}) {
        Resource r{range.address,std::vector<uint8_t>(range.bytes)};
        if (range.address == db.htile.address) {
            const Word expanded = 0xfffc000f;
            for (size_t i=0; i<range.bytes; i+=4) std::memcpy(r.bytes.data()+i,&expanded,4);
        }
        if (range.address == keys) std::ranges::fill(r.bytes,0xff);
        capture.resources.push_back(std::move(r));
    }
    const auto original = capture;
    size_t calls = 0;
    const auto result = execute_indexed_passes(capture,queue,[&](auto batch, auto memory) {
        check(batch.size()==1 && batch.front().ordinal==calls);
        check(resource_range(db.depth.address,db.depth.bytes,memory).front()==0);
        const auto stencil = std::ranges::find(memory,db.stencil.address,&Snapshot::address);
        check((stencil == memory.end()) == (calls == 1));
        auto update = [&](BufferRange r, uint8_t before, uint8_t after) {
            auto data = resource_range(r.address,r.bytes,memory);
            check(data.front() == before);
            Resource next{r.address,{data.begin(),data.end()}};
            next.bytes.front() = after;
            return next;
        };
        IndexedPassResult pass{{update(cb.color,calls,calls+1),update(cb.keys,255,255)}};
        if (calls != 1) pass.writes.push_back(update(db.stencil,calls/2,calls/2+1));
        ++calls;
        return pass;
    });
    check(calls==3 && result.writes.size()==3 && capture==original);

    // A stencil-only automatic strip retains exactly the same backing
    // but cannot share color writeback with the indexed pass.
    capture.resources.resize(1);
    capture.resources.front().bytes[4] = 6;
    capture.commands.words.resize(5);
    cx[0x200] = 0x701;
    cx[0x10b] = 0x333;
    cx[0x10c] = 0x01ffff00;
    cx[0x8e] = 0;
    cx[0x8f] = 15;
    cx[0x1c5] = 4;
    cx[0x1e0] = 0x20010001;
    add(cx,0x20000);
    auto strip = std::get<IndexedDrawStep>(reduce(capture).steps.at(0));
    strip.indices = {.draw_offset=20,.next_offset=23,.count=4,.automatic=true};
    check(same_indexed_attachment(strip,strip));
    check(!same_indexed_attachment(strip,post) && !same_indexed_attachment(post,strip));
    check(!indexed_stencil_continuation(strip,plain) && !indexed_stencil_continuation(plain,strip));

    // A D16 compare change and two nonzero write masks leave both
    // writeback planes intact, so one encoder can run both draws.
    capture.resources.resize(1);
    capture.resources.front().bytes[4] = 4;
    capture.commands.words.resize(5);
    cx[0x200] = 0x16;
    cx[0x8e] = 15;
    cx[0x10] = 0x80000181;
    cx[0x11] = 0x20000180;
    cx[0x31c] = 0x40730;
    cx[0x31e] = 0x48;
    add(cx,0x20000);
    add({{0x200,0x46},{0x8e,12}},0x21000);
    const auto d16 = reduce(capture);
    const auto& first = std::get<IndexedDrawStep>(d16.steps.at(0));
    const auto& second = std::get<IndexedDrawStep>(d16.steps.at(1));
    check(same_indexed_attachment(first,second) && same_indexed_attachment(second,first));
    check(!indexed_stencil_continuation(first,second));
    const auto plane = indexed_post_depth_layout(first).depth;
    check(indexed_post_depth_layout(first).element==2);
    capture.resources.push_back({0x40000,std::vector<uint8_t>(12)});
    std::vector<Resource> writes;
    for (auto range : {plane,indexed_attachment(first).color}) {
        capture.resources.push_back({range.address,std::vector<uint8_t>(range.bytes)});
        writes.push_back(capture.resources.back());
    }
    calls = 0;
    (void)execute_indexed_passes(capture,d16,[&](auto batch, auto) {
        check(batch.size()==2 && batch.front().ordinal==0 && batch.back().ordinal==1);
        ++calls;
        return IndexedPassResult{writes};
    });
    check(calls==1);
}

void padded_geometry_keys() {
    // Five by four 64 KiB color tiles use 5120 keys, but the acquired
    // buffer covers two 512x256 metadata blocks of 4096 bytes each.
    constexpr Word width = 640, height = 256;
    constexpr size_t active = 5 * 4 * 256, backing = 2 * 4096;
    auto cx = geometry_context();
    cx[7] = ((height-1) << 16) | (width-1);
    cx[0x31c] = 0x10040730;
    for (Word slot=0; slot<3; ++slot) {
        cx[0x3b0+slot] = ((width-1) << 14) | (height-1);
        cx[0x318+15*slot] = Word((color + slot*0x200000) >> 8);
        cx[0x325+15*slot] = Word((keys + slot*backing) >> 8);
    }
    SubmissionCapture capture{};
    capture.commands.address = 0x10000;
    capture.commands.words = {0xc0036400,0x30000,0,0x80000000,1};
    capture.resources.push_back({0x30000,{0x42,2,0,0,4,0,0,0}});
    append(capture,cx,0x40000);
    const auto queue = reduce(capture);
    const auto& first = std::get<IndexedDrawStep>(queue.steps.at(0));
    const auto layout = indexed_geometry_layout(first);
    check(layout.colors.targets.front().keys.bytes == active);
    std::vector<Resource> inputs;
    for (auto r : layout.writes()) {
        auto& bytes = inputs.emplace_back(Resource{r.address,std::vector<uint8_t>(r.bytes)}).bytes;
        if (r.address == keys) {
            std::ranges::fill(bytes,0x40);
            bytes.resize(backing);
            for (size_t i=active; i<backing; ++i) bytes[i] = uint8_t(i);
        } else if (r.address == layout.depth.htile.address) {
            const Word expanded = 0xfffc000f;
            for (size_t i=0; i<r.bytes; i+=4) std::memcpy(bytes.data()+i,&expanded,4);
        }
    }
    std::vector<Snapshot> memory;
    for (const auto& r : inputs) memory.push_back({r.address,r.bytes});
    auto rejects = [&](auto action, std::string_view reason) {
        try { action(); }
        catch (const Error& e) { check(e.reason == reason); return; }
        throw std::runtime_error("invalid padded geometry accepted");
    };
    rejects([&] { indexed_geometry_pass(first,memory); },"invalid_mrt_snapshot");
    for (auto wrong : {BufferRange{keys,active},BufferRange{keys+4096,backing}}) {
        const std::array proof{wrong};
        rejects([&] { indexed_geometry_pass(first,memory,{},proof); },"invalid_mrt_snapshot");
    }
    const std::array acquired{BufferRange{keys,backing}};
    const auto pass = indexed_geometry_pass(first,memory,{},acquired);
    const auto& target = pass.colors.targets.front();
    const auto plane = pass.key_plane(target);
    const auto writes = pass.writes();
    check(target.keys.bytes == active && plane.address == keys && plane.bytes == backing &&
          writes.size() == inputs.size() && writes[1].address == keys && writes[1].bytes == backing);
    auto outputs = inputs;
    for (const auto& t : pass.colors.targets) {
        auto it = std::ranges::find(outputs,t.keys.address,&Resource::address);
        check(it != outputs.end() && it->bytes.size() >= t.keys.bytes);
        std::fill_n(it->bytes.begin(),t.keys.bytes,0xff);
    }
    validate_indexed_geometry_planes(pass,memory,outputs,first.indices.draw_offset);
    for (size_t i : {active,backing-1}) {
        outputs[1].bytes[i] ^= 1;
        rejects([&] { validate_indexed_geometry_planes(pass,memory,outputs,first.indices.draw_offset); },
                "invalid_geometry_keys");
        outputs[1].bytes[i] ^= 1;
    }
    outputs[1].bytes.resize(active);
    rejects([&] { validate_indexed_geometry_planes(pass,memory,outputs,first.indices.draw_offset); },
            "invalid_geometry_outputs");
}

void geometry() {
    auto cx = geometry_context();
    SubmissionCapture capture{};
    capture.commands.address = 0x10000;
    capture.commands.words = {0xc0036400,0x30000,0,0x80000000,1};
    capture.resources.push_back({0x30000,{0x42,2,0,0,4,0,0,0}});
    append(capture,cx,0x40000);
    // Reuse the same context and change only the draw's index range.
    auto& w = capture.commands.words;
    w.insert(w.end(),{0xc0002f00,1,0xc0012600,0x40010,0,0xc0001300,6,0xc0017a00,0x20000243,0x400,0xc0033500,6,0,6,0});
    capture.resources.push_back({0x40000,std::vector<uint8_t>(28)});
    const auto queue = reduce(capture);
    const auto& first = std::get<IndexedDrawStep>(queue.steps.at(0));
    check(indexed_geometry_route(first));
    const auto layout = indexed_geometry_layout(first);
    check(layout.colors.targets.size()==3 && layout.writes().size()==9);
    std::vector<Resource> outputs;
    for (auto r : layout.writes()) {
        Resource input{r.address,std::vector<uint8_t>(r.bytes)};
        if (r.address == layout.depth.htile.address)
            for (size_t i=0; i<r.bytes; i+=4) {
                const Word expanded = 0xfffc000f;
                std::memcpy(input.bytes.data()+i,&expanded,4);
            }
        capture.resources.push_back(input);
        if (r.address != layout.depth.htile.address) std::ranges::fill(input.bytes,0xff);
        outputs.push_back(std::move(input));
    }
    const auto original = capture;
    size_t calls = 0;
    auto run = [&](const auto& writes,const IndexedSegments* plan = nullptr) {
        return execute_indexed_passes(capture,queue,[&](auto batch, auto) {
            ++calls;
            check(batch.size()==2);
            return IndexedPassResult{writes};
        },plan);
    };
    check(run(outputs).writes == outputs && calls==1 && capture==original);
    auto reject = [&](auto action,std::string_view reason,size_t renders=0) {
        calls = 0;
        try { action(); }
        catch (const Error& e) { check(e.reason==reason && calls==renders); return; }
        throw std::runtime_error("invalid geometry accepted");
    };
    {
        // Inherit the previous submission's clear only for one uninterrupted
        // geometry encoder. A split cannot give the first batch partial credit.
        const auto fill = layout.depth.htile;
        const auto proof = indexed_batch_fill(queue,fill);
        check(proof && proof->address == fill.address && proof->bytes == fill.bytes);
        check(!indexed_batch_fill(queue,{}));
        check(!indexed_batch_fill(queue,BufferRange{fill.address+4,fill.bytes}));
        check(!indexed_batch_fill(queue,BufferRange{fill.address,fill.bytes-4}));
        for (size_t i=0; i<=queue.steps.size(); ++i) {
            auto mixed = queue;
            mixed.steps.insert(mixed.steps.begin()+i,GridStep{});
            check(!indexed_batch_fill(mixed,fill));
        }
        auto split = queue;
        split.steps.insert(split.steps.begin()+1,SyncStep{});
        check(!indexed_batch_fill(split,fill));
        auto changed = queue;
        auto different = cx;
        different[0x12] = different[0x14] = 0x4000;
        changed.steps.back() = draw(different);
        check(!indexed_batch_fill(changed,fill));

        // Move the second draw behind a genuine terminal growth jump.
        // The child inherits the first draw's attachment registers.
        constexpr Word child = 0xa0000, count = 15;
        std::vector<Word> root(w.begin(),w.end()-count);
        root.insert(root.end(),{0xc00c3f00,1,0,0,0,0,0,0,child,0,count,0,0,0});
        std::vector<Snapshot> snapshots;
        for (const auto& r : capture.resources) snapshots.push_back({r.address,r.bytes});
        snapshots.push_back({child,{reinterpret_cast<const uint8_t*>(w.data()+w.size()-count),count*4}});
        const auto chain = plan_indexed_segments({root,snapshots},capture.commands.address,IndexedTailPolicy::uma);
        check(chain.draws == 2 && chain.segments.size() == 2 &&
              chain.segments.front().queue.steps.size() == 1 && chain.segments.back().queue.steps.size() == 1);
        const auto inherited = indexed_batch_fill(chain,fill);
        check(inherited && inherited->address == fill.address && inherited->bytes == fill.bytes);
        check(!indexed_batch_fill(chain,{}));
        check(!indexed_batch_fill(chain,BufferRange{fill.address+4,fill.bytes}));
        check(!indexed_batch_fill(chain,BufferRange{fill.address,fill.bytes-4}));
        auto altered = chain;
        altered.segments.back().queue.steps.front() = changed.steps.back();
        check(!indexed_batch_fill(altered,fill));
        for (size_t i=0; i<2; ++i) {
            auto interrupted = chain;
            auto& steps = interrupted.segments[i].queue.steps;
            steps.insert(i ? steps.begin() : steps.end(),SyncStep{});
            check(!indexed_batch_fill(interrupted,fill));
            steps[i ? 0 : 1] = GridStep{};
            check(!indexed_batch_fill(interrupted,fill));
        }

        auto pending = capture;
        for (auto& r : pending.resources) {
            if (r.address == layout.depth.depth.address) std::ranges::fill(r.bytes,0xab);
            if (r.address == fill.address) std::ranges::fill(r.bytes,0);
        }
        auto replay = [&](const IndexedQueue& q, std::optional<BufferRange> previous) {
            return execute_indexed_passes(pending,q,[&](auto batch,auto) {
                ++calls;
                check(batch.size()==2 && batch.front().current_fill && !batch.back().current_fill);
                check(batch.front().current_fill->address == fill.address &&
                      batch.front().current_fill->bytes == fill.bytes);
                return IndexedPassResult{outputs};
            },nullptr,{},0,previous);
        };
        calls = 0;
        check(replay(queue,fill).writes == outputs && calls==1);
        reject([&] { replay(queue,{}); },"unsupported_indexed_htile_state");
        reject([&] { replay(split,fill); },"unsupported_indexed_htile_state");
        auto mixed = queue;
        mixed.steps.push_back(GridStep{});
        reject([&] { replay(mixed,fill); },"unsupported_indexed_htile_state");
        // Even an exact range from the preceding queue is insufficient
        // if a single byte of HTILE has since changed.
        pending.resources.back().bytes.back() = 1;
        reject([&] { replay(queue,fill); },"invalid_indexed_geometry_fill");
    }
    for (auto reg : {0x12u,0x13u,5u}) {
        auto bad = cx;
        bad[reg] = 0x400;
        if (reg != 5) bad[reg+2] = 0x400;
        reject([&] { indexed_geometry_layout(draw(bad)); },"indexed_index_alias");
    }
    auto alias = cx;
    alias[0x12] = alias[0x14] = alias[0x318];
    alias[0x1a] = alias[0x1c] = alias[0x390];
    reject([&] { indexed_geometry_layout(draw(alias)); },"indexed_geometry_alias");
    auto changed = cx;
    changed[7]++;
    reject([&] { indexed_geometry_layout(draw(changed)); },"indexed_geometry_dimensions");
    changed = cx;
    changed[0x200] = 2;
    const auto readonly = indexed_geometry_layout(draw(changed));
    check(readonly != layout && readonly.writes().size()==6);
    check(!same_indexed_attachment(first,draw(changed)));
    std::vector<Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address,r.bytes});
    {
        // A proven depth-only clear supersedes stale D32 pixels, not S8.
        auto inputs = memory;
        const auto fill = layout.depth.htile;
        std::vector<uint8_t> stale(layout.depth.depth.bytes,0xab);
        std::vector<uint8_t> stencil(layout.depth.stencil.bytes,0x42);
        std::vector<uint8_t> zero(fill.bytes);
        for (auto& r : inputs) {
            if (r.address == layout.depth.depth.address) r.data = stale;
            if (r.address == layout.depth.stencil.address) r.data = stencil;
            if (r.address == fill.address) r.data = zero;
        }
        reject([&] { indexed_geometry_pass(first,inputs); },"unsupported_indexed_htile_state");
        const auto pass = indexed_geometry_pass(first,inputs,fill);
        check(pass == layout && pass.current_fill && !layout.current_fill);
        const auto src = indexed_geometry_depth(pass,inputs);
        check(src.current_fill);
        auto linear = indexed_depth_decode(pass.depth,src);
        check(linear.depth.size()==64*64*4 && linear.stencil.size()==64*64);
        check(std::ranges::all_of(linear.depth,[](auto b){ return b==0; }));
        check(std::ranges::all_of(linear.stencil,[](auto b){ return b==0x42; }));
        const Word z = 0x3f000000;
        std::memcpy(linear.depth.data(),&z,4);
        auto db = indexed_depth_writeback(pass.depth,src,linear.depth,linear.stencil);
        check(!std::memcmp(db.depth.data()+indexed_depth_offset(64,4,0,0),&z,4) &&
              db.depth.back()==0xab && db.stencil==stencil && db.htile==outputs.back().bytes);
        auto written = outputs;
        written[6].bytes = std::move(db.depth);
        written[7].bytes = std::move(db.stencil);
        written[8].bytes = std::move(db.htile);
        validate_indexed_geometry_outputs(pass,inputs,written,0);
        written.back().bytes.back() = 0;
        reject([&] { validate_indexed_geometry_outputs(pass,inputs,written,0); },"invalid_geometry_htile");
        for (auto bad : {BufferRange{fill.address+4,fill.bytes},BufferRange{fill.address,fill.bytes-4},
                         BufferRange{fill.address,fill.bytes+4},BufferRange{}})
            reject([&] { indexed_geometry_pass(first,inputs,bad); },"invalid_indexed_geometry_fill");
        for (auto field : {&IndexedDepthLayout::depth_only_keys,&IndexedDepthLayout::stencil_keys,
                           &IndexedDepthLayout::write_depth}) {
            auto bad = pass;
            bad.depth.*field = !(bad.depth.*field);
            reject([&] { indexed_geometry_depth(bad,inputs); },"invalid_indexed_geometry_fill");
        }
        auto bad = pass;
        bad.depth.element = 2;
        reject([&] { indexed_geometry_depth(bad,inputs); },"invalid_indexed_geometry_fill");
        auto clear = cx;
        clear[0xb] = 0x3f800000;
        bad = indexed_geometry_layout(draw(clear));
        bad.current_fill = fill;
        reject([&] { indexed_geometry_depth(bad,inputs); },"invalid_indexed_geometry_fill");
        zero.back() = 1;
        reject([&] { indexed_geometry_depth(pass,inputs); },"invalid_indexed_geometry_fill");
        reject([&] { indexed_geometry_pass(first,memory,fill); },"invalid_indexed_geometry_fill");
    }
    const auto only_colors = std::span(outputs).first(6);
    validate_indexed_geometry_outputs(readonly,memory,only_colors,0);
    reject([&] { validate_indexed_geometry_outputs(readonly,memory,outputs,0); },"invalid_geometry_outputs");
    memory.erase(memory.end()-2);
    reject([&] { indexed_geometry_depth(readonly,memory); },"missing_range");
    changed = cx;
    changed[0x12] = changed[0x14] = 0x4000;
    check(indexed_geometry_layout(draw(changed)) != layout);
    check(!same_indexed_attachment(first,draw(changed)));
    IndexedSegments guarded;
    guarded.guard_inputs.push_back({layout.depth.stencil.address+4,8});
    reject([&] { run(outputs,&guarded); },"indexed_guard_alias");
    capture.resources.back().bytes.push_back(0);
    reject([&] { run(outputs); },"invalid_indexed_depth_snapshot");
    capture.resources.back().bytes.pop_back();
    capture.resources.back().bytes.front() = 0;
    reject([&] { run(outputs); },"unsupported_indexed_htile_state");
    capture = original;
    auto bad = outputs;
    bad[1].bytes.back() = 0;
    reject([&] { run(bad); },"invalid_geometry_keys",1);
    bad = outputs;
    bad.back().bytes.back() = 0;
    reject([&] { run(bad); },"invalid_geometry_htile",1);
    bad.pop_back();
    reject([&] { run(bad); },"invalid_geometry_outputs",1);
    bad = outputs;
    bad[6].bytes.pop_back();
    reject([&] { run(bad); },"invalid_geometry_outputs",1);
    check(capture == original);
}

void version_budget() {
    IndexedVersionBudget budget;
    constexpr size_t single = 128u << 20;
    auto reject_charge = [&](size_t bytes) {
        const auto before = budget.remaining;
        try { budget.charge(bytes,27); }
        catch (const Error& e) {
            check(e.offset == 27 && std::string_view(e.reason) == "indexed_working_set_limit" &&
                  budget.remaining == before);
            return;
        }
        throw std::runtime_error("accepted invalid indexed version charge");
    };
    reject_charge(0);
    reject_charge(single+1);
    reject_charge(SIZE_MAX);
    budget.charge(single,0);
    auto projected = budget;
    projected.charge(single,1);
    check(projected.remaining == 0 && budget.remaining == single);
    // Repeated updates consume the cumulative allowance independently.
    for (unsigned i=0; i<15; ++i) budget.charge(8u<<20,i+1);
    reject_charge((8u<<20)+1);
    budget.charge(8u<<20,16);
    reject_charge(1);
    // Only synchronized replacements may consume the additional version.
    budget.charge(single,0,false,true);
    check(!budget.replacement_remaining && !budget.remaining);
    reject_charge(1);
    auto display=IndexedVersionBudget::postprocess();
    check(!display.replacement_remaining);
    for (unsigned i=0;i<9;++i) display.charge(single,i,i%2);
    check(!display.remaining && !display.geometry_remaining);
    auto invalid = [&](size_t n) {
        try { display.charge(n,21,true); }
        catch (const Error& e) {
            check(e.reason==std::string_view("indexed_working_set_limit") && e.offset==21);
            return;
        }
        throw std::runtime_error("oversized display pass accepted");
    };
    invalid(1);
    display = IndexedVersionBudget::postprocess();
    invalid(single+1);
    check(display.remaining==9*single);
    // Six 3840x2160 targets, their keys, D32/S8 and HTILE.
    IndexedVersionBudget wide;
    for (size_t plane : {66846720u,261120u,33423360u,163840u,33423360u,163840u,
                         33423360u,163840u,33423360u,163840u,33423360u,163840u,
                         33423360u,8847360u,655360u}) wide.charge(plane,0,true);
    check(wide.geometry_remaining==0 && wide.remaining==(384u<<20)-277969920u);
    wide.charge(wide.remaining,0,true);
    try { wide.charge(1,0,true); }
    catch (const Error& e) { check(e.reason==std::string_view("indexed_working_set_limit")); return; }
    throw std::runtime_error("oversized geometry accepted");
}

enum class Boundary { adjacent, changed, event, acquire };

void grouping(Boundary boundary, bool extra_exports = false) {
    SubmissionCapture capture{};
    capture.commands.address = 0x10000;
    auto cx = target(0x40714,128,3);
    if (extra_exports) {
        cx[0x8e] = 15;
        cx[0x8f] = 0xff;
        cx[0x1c5] = 0x59;
    }
    append(capture,cx,0x40000);
    auto& words = capture.commands.words;
    if (boundary == Boundary::event) words.insert(words.end(),{0xc0004600,0x407});
    if (boundary == Boundary::acquire)
        words.insert(words.end(),{0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0});
    if (boundary == Boundary::changed) cx[0x318] += 16;
    // Changing only the disabled export must preserve one single-target batch.
    if (extra_exports) cx[0x1c5] = 0x49;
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
    display_tail();
    version_budget();
    geometry();
    padded_geometry_keys();
    stencil_continuation();
    dense();
    plain_tiles();
    bgra_dcc();
    packed();
    wide();
    mesh_targets();
    dual_targets();
    grouping(Boundary::adjacent,true);
    for (auto boundary : {Boundary::adjacent,Boundary::changed,Boundary::event,Boundary::acquire})
        grouping(boundary);
}
