#pragma once

#include "scoped_chain_sync.hpp"
#include "scoped_chain_draw.hpp"

namespace {
void test_chain_geometry() {
    using W = uint32_t;
    const auto surface = gpu::rgba_tiles(0x800000,16,16);
    std::map<W,W> cx{initial_scissors.begin(),initial_scissors.end()};
    cx[0xc]=0;
    cx[0xd]=0x100010;
    cx[0x90]=0x80050001;
    cx[0x94]=0x80000006;
    cx[0x95]=0x000e000f;
    cx[0x292]=2;
    cx[0x1e0]=0x20010001;
    cx[0x1b6]=2;
    cx[0x191]=0;
    cx[0x192]=0x403;
    const std::array viewport{4.f,8.f,-4.f,8.f,1.f,0.f};
    for (W i=0;i<6;++i) cx[0x10f+i]=std::bit_cast<W>(viewport[i]);
    constexpr uint64_t buffer=0x1234567800;
    std::map<W,W> sh{{0x8b,0x30004},{0x8c,W(buffer>>4)},{0x8d,W(buffer>>36)|(7<<12)},
                     {0xb,4},{0xc,0x76540000},{0xd,0}};
    auto resolve=[&](W first,W count) {
        return resolve_chain_draw([&](W r){return cx.at(r);},[&](W r){return sh.at(r);},
            4,first,count,16,16,[](bool ok){if (!ok) throw std::runtime_error("bad_state");});
    };
    auto reject=[](auto run) {
        try { run(); }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("invalid_chain_geometry_accepted");
    };
    reject([&]{resolve(0,4);});
    reject([&]{resolve(UINT32_MAX-2,3);});
    cx[0x95]=0x40004;
    reject([&]{resolve(0,3);});
    cx[0x95]=0xe000f;
    auto draw=resolve(1,6);
    check(draw.pixel[0]==0x76540000 && draw.scissor==std::array<W,4>{6,5,15,14});
    // Load by absolute vertex ID, export PARAM3 and select it through
    // ATTR1. The leading record must be skipped. Two complementary faces
    // use different provoking colors, exposing repeated local IDs.
    const std::array<W,26> vs{
        0xbefc03ff,0x1003,0xbf900009,0xbefe0381,0xbeff0380,0xf8000941,0,0xbefe0387,
        0x8f808408,0x8701ff01,65535,0x8801ff01,65536,0xbe8203ff,112,0xbe8303ff,0x30005004,
        0xd569000a,(261u<<9)|144u,0xe0381000,0x80000c0a,0xf80008cf,0x0f0e0d0c,
        0xf800023f,0x0f0e0d0c,0xbf810000};
    std::array<W,10> ps{0xbefc0302,0xc8120702,0xc8160602,0xc81a0502,0xc81e0402,
                              0x5e100b04,0x5e120f06,0xf8001c0f,0x0908,0xbf810000};
    const std::array<std::array<float,4>,7> values{{
        {0,0,0,0},{-1,1,0,1},{1,1,0,1},{-1,-1,0,1},
        {1,-1,1,1},{-1,-1,1,1},{1,1,1,1}}};
    auto bytes=[](const auto& v) {
        return std::span(reinterpret_cast<const uint8_t*>(v.data()),sizeof(v));
    };
    auto read=[&](uint64_t at,size_t n) {
        check(at==buffer && n==sizeof(values));
        return bytes(values);
    };
    std::vector<uint8_t> original(surface.size,0xa5);
    ScopedChainState::Image image{surface,{},original};
    auto execute=[&] {
        stage_chain_triangles(draw,bytes(vs),bytes(ps),read,[&](auto triangle){image.triangle(triangle);});
    };
    execute();
    auto expected=original;
    for (W y=5;y<12;++y) for (W x=6;x<12;++x) {
        const W color=x+y+1<16 ? 0x00ff00ff : 0xff00ffff;
        std::memcpy(expected.data()+gpu::guest_surface_offset(surface,x,y),&color,4);
    }
    check(image.pixels==expected);
    draw=resolve(5,3);
    reject(execute); // last vertex beyond the bound view
    draw=resolve(1,3);
    draw.interpolants[1]=0x402;
    reject(execute);
    check(image.pixels==expected);

    // Replace one interpolation with V_MOV_B32 v4,s0. Only the PS
    // binding contributes red. The vertex descriptor remains unchanged.
    draw=resolve(1,3);
    draw.pixel[0]=std::bit_cast<W>(.5f);
    ps[1]=0x7e080200;
    execute();
    check(image.pixels[gpu::guest_surface_offset(surface,6,5)]==128);

    cx[0x204]=0x80000;
    cx[0x205]=0x1000248;
    using namespace scoped_detail;
    std::array<ScopedEffectVertex,3> corners{};
    corners[0].position={.5f,-.5f,0,1};
    corners[1].position={-.5f,.5f,0,1};
    corners[2].position={.5f,.5f,0,1};
    for (auto& v:corners) v.color={0,1,0,1};
    auto pixels=original;
    auto rectangle=[&] {
        raster_chain_effect_to(corners,EffectPixel{},cx,read,surface,
            [&](bool clear){check(!clear);return std::span(pixels);},nullptr,draw.scissor,{0,0,16,16});
    };
    rectangle();
    expected=original;
    for (W y=5;y<12;++y) for (W x=6;x<12;++x) {
        constexpr W green=0xff00ff00;
        std::memcpy(expected.data()+gpu::guest_surface_offset(surface,x,y),&green,4);
    }
    check(pixels==expected);
    corners[2].position[0]=0;
    reject(rectangle);

    // Compare the identity optimization with the general rasterizer on
    // the same textured draw by reordering the three supplied corners.
    const auto wide=gpu::rgba_tiles(0x800000,129,3);
    EffectPixel pixel;
    pixel.textured=true;
    pixel.image={0x9000,0x03800000,32|(2<<14),0x91b00fac,0,0x700000,0,0};
    std::vector<uint8_t> texture(wide.size);
    for (size_t i=0;i<texture.size();++i) texture[i]=uint8_t(i*17);
    for (unsigned i=0;i<3;++i) {
        const float u=i==2, v=i!=0;
        corners[i]={{2*u-1,1-2*v,0,1},{1,1,1,1},{u,v}};
    }
    auto render=[&] {
        std::vector<uint8_t> out(wide.size,0x56);
        raster_chain_effect_to(corners,pixel,cx,[&](uint64_t at,size_t n){
            check(at==0x900000 && n==wide.size);
            return std::span<const uint8_t>(texture);
        },wide,[&](bool){return std::span(out);},nullptr,{0,0,129,3},{0,0,129,3});
        return out;
    };
    for (W blend:{0x20010001u,0x65010501u}) {
        cx[0x1e0]=blend;
        auto fast=render();
        std::swap(corners[0],corners[2]);
        check(render()==fast);
        std::swap(corners[0],corners[2]);
    }
}

void test_chain_forwarding() {
    test_chain_geometry();
    constexpr uint64_t source=0x10000, destination=0x20000;
    ScopedChainState state;
    auto& pixels=state.images[source].pixels;
    pixels.resize(128);
    for (unsigned i=0;i<pixels.size();++i) pixels[i]=uint8_t(i);
    unsigned calls=0;
    auto guest=[&](uint64_t,size_t n) {
        ++calls;
        return std::vector<uint8_t>(n,0xee);
    };
    check(state.read(destination,source,128,guest)==pixels);
    check(state.read(destination,source+125,3,guest)==std::vector<uint8_t>{125,126,127});
    auto reject=[&](uint64_t target,uint64_t at,size_t n,std::string_view reason) {
        try { (void)state.read(target,at,n,guest); }
        catch (const std::runtime_error& error) {
            check(reason==error.what());
            return;
        }
        throw std::runtime_error("accepted_invalid_forwarding");
    };
    reject(source,source+4,8,"scoped_chain_input_alias");
    reject(destination,source-1,2,"scoped_chain_input_alias");
    reject(destination,source+127,2,"scoped_chain_input_alias");
    reject(destination,UINT64_MAX-2,4,"invalid_scoped_chain_input");
    check(!calls);
    for (auto at : {source-4,source+128})
        check(state.read(destination,at,4,guest)==std::vector<uint8_t>(4,0xee));
    check(calls==2);
}

void test_scoped_chain(cpu::Engine& engine, const services::ScopedMap& mappings,
                       auto store, auto snapshot, auto recapture) {
    constexpr auto child = descriptor + 80;
    constexpr auto jump = [](uint64_t target, uint32_t count) {
        return std::array<uint32_t,4>{0xc0023f00,lo(target),hi(target),0x2f300000 | count};
    };
    constexpr std::array<uint32_t,20> parent{
        0xc0004600,0x40f, 0xc0004600,0x410, 0xc0004600,0x407, 0xc0004200,0,
        0xc0065800,0,guest_page>>8,0,lo(base>>8),hi(base>>8),0x19,0x2d388,
        0xc0023f00,lo(child),hi(child),0x2f3000b8};
    auto submit = [&](auto words) {
        store(dcb,words);
        store(descriptor,std::array<uint64_t,2>{dcb,words.size()});
        return recapture();
    };
    auto resolve = [&](auto& capture) {
        return resolve_scoped_chain(engine,mappings,capture,descriptor);
    };
    auto reject = [&](auto words) {
        auto capture = submit(words);
        const auto before = capture;
        const auto memory = snapshot();
        try { resolve(capture); }
        catch (const std::runtime_error&) {
            check(before == capture && snapshot() == memory);
            return;
        }
        throw std::runtime_error("invalid_chain_accepted");
    };

    store(child,jump(dcb,4));
    reject(jump(child,4));
    reject(jump(dcb,4));
    reject(jump(child,0));
    reject(jump(child+1,4));
    reject(jump(descriptor,4));
    reject(jump(slot,4)); // GPU visible, outside the owner's mappings.
    reject(jump(base+guest_page-8,4));
    auto invalid = jump(child,4);
    invalid.back() ^= 1u<<20;
    reject(invalid);
    reject(std::array<uint32_t,5>{0xc0023f00,lo(child),hi(child),0x2f300004,0xffff1000});

    // An embedded header in a NOP payload must never be followed.
    auto embedded = submit(std::array<uint32_t,5>{0xc0031000,0xc0023f00,0,0,0x2f300004});
    const auto original = embedded;
    check(resolve(embedded).parents.empty() && embedded == original);

    // Verify both sides of the jump-depth limit on disjoint little buffers.
    for (unsigned i=0; i<16; ++i) store(child+i*16,jump(child+(i+1)*16,4));
    store(child+16*16,std::array<uint32_t,4>{0xc0021000});
    reject(jump(child,4));
    auto deep = submit(jump(child+16,4));
    check(resolve(deep).parents.size()==16 && deep.commands.address==child+16*16);

    engine.protect_gpu_readonly(base,guest_page);
    std::array<uint32_t,184> terminal{0xc0b61000};
    store(child,terminal);
    auto captured = submit(parent);
    const auto root = captured.commands;
    const auto chain = resolve(captured);
    check(chain.parents.size()==1 && chain.parents.front()==root && captured.commands.address==child &&
          std::ranges::equal(captured.commands.words,terminal));
    store(child,0u);
    check(captured.commands.words.front()==terminal[0]);
    engine.protect_data(base,guest_page,6);

    // Two release/wait pairs bracket a synthetic draw. The callback consumes
    // only register and draw packets, with the flip still pending.
    constexpr uint64_t tag=labels+24;
    std::vector<uint32_t> words;
    auto append=[&](std::initializer_list<uint32_t> block) {
        words.insert(words.end(),block);
    };
    auto signal=[&](uint32_t value) {
        append({0xc0064900,0x528,0x20010000,lo(tag),hi(tag),value,0,0,
                0xc0027904,0x342,0xc8010000|hi(tag),lo(tag),
                0xc0053c00,0x13,lo(tag),hi(tag),value,UINT32_MAX,0x19,
                0xc0017904,0x342,0xc8000000});
    };
    append({0xc0064900,0x06000528,0x20010000,lo(labels),hi(labels),0,0,0,
            0xc0064900,0x04000528,0x60010000,lo(labels+8),hi(labels+8),0,0,0,
            0xc0065800,0,0,0,0,0,0x19,0x2c380,
            0xc0064900,0x06000528,0x20010000,lo(labels+16),hi(labels+16),4,0,0});
    signal(1);
    const auto draw_at=words.size();
    for (unsigned i=0;i<17;++i) append({0xc0027600,i*2,0,0});
    append({0xc0002f00,1,0xc0017900,0x24a,0,0xc0012d00,3,2});
    const auto draw_end=words.size();
    append({0xc0004600,0x2e});
    signal(2);
    append({0xc0065800,0x80000000,guest_page>>8,0,lo(base>>8),hi(base>>8),0x19,0x9000,
            0xc004105c,5,1,1,lo(payload),hi(payload),
            0xc0064900,0x04000528,0x60010000,lo(labels+32),hi(labels+32),0,0,0,
            0xc0064900,0x0630e528,0x40010000,lo(labels+40),hi(labels+40),1,0,0});
    check(words.size()==terminal.size());
    std::ranges::copy(words,terminal.begin());
    // A failed parser must not sample a clock, invoke a draw or publish any
    // write. A draw rejection may follow staged releases, never a commit.
    auto check_failure=[&](const auto& capture, const auto& chain, bool fail_draw=false) {
        auto original=capture;
        const auto before=snapshot();
        ScopedWriteSet journal(engine,mappings,capture,descriptor);
        unsigned draws=0, clocks=0;
        try {
            stage_scoped_chain(capture,chain,journal,[&] {return tick+clocks++;},
                [&](auto packets, auto& writes, uint32_t, uint32_t) {
                    ++draws;
                    check(writes.size()==4);
                    ScopedChainState state;
                    ScopedQueueRegisters pending_registers;
                    stage_scoped_chain_draw(engine,mappings,services::ScopedShader{},state,
                        pending_registers,packets,writes,[](auto...) {return false;});
                });
        } catch (const std::runtime_error& e) {
            check(std::string_view(e.what())==(fail_draw ? "unsupported_scoped_chain_draw" :
                  "unsupported_scoped_submission"));
            check(snapshot()==before && original==capture && draws==unsigned(fail_draw) &&
                  clocks==unsigned(fail_draw) && journal.size()==(fail_draw ? 4 : 0));
            return;
        }
        throw std::runtime_error("missing_chain_failure");
    };
    {
        store(child,terminal);
        auto invalid_parent=parent;
        invalid_parent[7]=1; // invalid payload for PFP_SYNC_ME at word 6
        auto capture=submit(invalid_parent);
        capture.sequence=41;
        auto parents=resolve(capture);
        check_failure(capture,parents);

        auto malformed=terminal;
        malformed[draw_at]=0xc002fe00; // unknown packet, redact payload
        malformed[draw_at+1]=0xdeadbeef;
        store(child,malformed);
        capture=submit(parent);
        capture.sequence=42;
        parents=resolve(capture);
        check_failure(capture,parents);

        malformed=terminal;
        malformed[draw_at+1]=0x8c; // valid first SET_SH_REG, invalid second register slot
        store(child,malformed);
        capture=submit(parent);
        capture.sequence=43;
        parents=resolve(capture);
        check_failure(capture,parents,true);
    }
    auto stage=[&](const auto& packets, bool stale=false) {
        store(child,packets);
        auto capture=submit(parent);
        auto parents=resolve(capture);
        ScopedWriteSet journal(engine,mappings,capture,descriptor);
        const auto before=snapshot();
        unsigned clocks=0, draws=0;
        auto result=stage_scoped_chain(capture,parents,journal,[&] {return tick+clocks++;},
            [&](auto span, auto& writes, uint32_t handle, uint32_t index) {
                check(std::ranges::equal(span,std::span(words).subspan(draw_at,draw_end-draw_at)));
                check(handle==5 && index==1 && writes.size()==4);
                ++draws;
            });
        check(before==snapshot() && result.handle==5 && result.index==1 && result.argument==payload &&
              draws==1 && clocks==2 && result.sync.acquires==3 && result.sync.waits==2 &&
              result.sync.releases==7);
        if (stale) store(dcb,0u);
        journal.commit();
    };
    auto rejected=[&](auto packets, std::string_view reason, bool stale=false) {
        const auto before=snapshot();
        try { stage(packets,stale); }
        catch (const std::runtime_error& error) {
            const auto after=snapshot();
            check(reason==error.what() &&
                  std::ranges::equal(std::span(before).last(guest_page-(labels-base)),
                                     std::span(after).last(guest_page-(labels-base))));
            return;
        }
        throw std::runtime_error("invalid_chain_stage_accepted");
    };
    store(labels,std::array<uint64_t,6>{UINT64_MAX,0,UINT64_MAX,UINT64_MAX,0,0});
    auto bad=terminal;
    bad[148]=1;
    rejected(bad,"unsatisfied_scoped_wait");
    bad=terminal;
    bad[183]=1;
    rejected(bad,"unsupported_scoped_submission");
    bad=terminal;
    bad[179]=lo(dcb);
    rejected(bad,"scoped_write_input_alias");
    rejected(terminal,"stale_scoped_commands",true);
    stage(terminal);
    std::array<uint8_t,48> bytes{};
    engine.read(labels,bytes);
    check(std::bit_cast<std::array<uint64_t,6>>(bytes)==std::array<uint64_t,6>{
        0xffffffff00000000,tick,0xffffffff00000004,0xffffffff00000002,tick+1,1});

    // A render wait selects a reusable display slot before any draw.
    // Unlike a label wait, this requires validation against video state.
    auto render=[&](const auto& packets,auto wait,std::string_view error={}) {
        auto head=parent;
        head.back()=0x2f300000|uint32_t(packets.size());
        engine.write(child,{reinterpret_cast<const uint8_t*>(packets.data()),packets.size()*4});
        auto capture=submit(head);
        auto parents=resolve(capture);
        ScopedWriteSet writes(engine,mappings,capture,descriptor);
        const auto before=snapshot();
        unsigned draws=0;
        try {
            auto result=stage_scoped_chain(capture,parents,writes,[] {return tick;},
                [&](auto,auto&,uint32_t,uint32_t) {++draws;},wait);
            check(error.empty() && draws==1 && result.sync.waits==3 && result.handle==5 &&
                  result.index==1 && snapshot()==before);
        } catch (const std::runtime_error& e) {
            check(!error.empty() && error==e.what() && !draws && !writes.size() && snapshot()==before);
        }
    };
    unsigned waits=0;
    auto validate=[&](uint32_t handle,uint32_t index) {
        check(handle==5 && index==1);
        ++waits;
    };
    auto waiting=words;
    waiting.insert(waiting.begin()+32,{0xc0021018,5,1,0});
    render(waiting,validate);
    check(waits==1);
    constexpr auto unsupported="unsupported_scoped_submission";
    render(waiting,nullptr,unsupported);
    render(waiting,[](uint32_t,uint32_t) {throw std::runtime_error("scoped_render_would_block");},
           "scoped_render_would_block");
    waiting[33]=0;
    render(waiting,validate,unsupported);
    waiting[33]=5;
    waiting[35]=1;
    render(waiting,validate,unsupported);
    check(waits==1);
    waiting[35]=0;
    waiting.insert(waiting.begin()+36,{0xc0021018,5,1,0});
    render(waiting,validate,unsupported);
    auto late=words;
    late.insert(late.begin()+draw_end,{0xc0021018,5,1,0});
    render(late,validate,unsupported);

    // A later submission issues two draws before the guest has published
    // its continuation. It has a new serial, but no display flip.
    words.resize(162);
    words[133]=0x52b;
    words[155]=0x82000000;
    append({0xc0027600,0x8c,5,6,0xc0012d00,3,2});
    append({0xc0001000,0,0xc0005900,0,0xc0023f00,0,0,0x2f300000});
    auto next_parent=parent;
    next_parent.back()=0x2f300000|uint32_t(words.size());
    auto pending=submit(next_parent);
    pending.sequence=3;
    engine.write(child,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
    const auto paused=resolve(pending);
    const auto rewind=child+4*(words.size()-6);
    check(paused.rewind==rewind && pending.commands.words==words && pending.sequence==3);
    auto ready=[&] {return scoped_rewind_ready(engine,mappings,paused,pending);};
    check(!ready());
    const auto before=snapshot();
    ScopedWriteSet journal(engine,mappings,pending,descriptor);
    unsigned draws=0;
    auto result=stage_scoped_chain(pending,paused,journal,[] {return tick+2;},
        [&](auto span,auto& writes,uint32_t handle,uint32_t index) {
            const auto expected=draws ? std::span(words).subspan(162,7) :
                                        std::span(words).subspan(draw_at,draw_end-draw_at);
            check(!handle && !index && std::ranges::equal(span,expected) && writes.size()==4+draws);
            ++draws;
        });
    check(draws==2 && !result.handle && !result.sync.interrupt && result.sync.waits==2 &&
          result.sync.releases==5 && snapshot()==before && !ready());
    journal.commit();
    engine.read(labels,bytes);
    check(std::bit_cast<std::array<uint64_t,6>>(bytes)==std::array<uint64_t,6>{
        0xffffffff00000000,tick+2,0xffffffff00000004,0xffffffff00000002,tick+1,1});
    auto invalid_rewind=[&] {
        try { ready(); }
        catch (const std::runtime_error& error) {
            check(std::string_view(error.what())=="invalid_scoped_rewind");
            return;
        }
        throw std::runtime_error("invalid_rewind_accepted");
    };
    constexpr auto continuation=base+0x1000;
    const std::array<uint32_t,14> tail{
        0xc004105c,5,0,1,9,0,0xc0064900,0x528,0x40010000,lo(labels+40),hi(labels+40),2,0,0};
    store(continuation,tail);
    store(rewind+4,0x80000000u);
    invalid_rewind(); // valid bit without a target
    store(rewind+8,jump(slot,4));
    invalid_rewind(); // outside the submitting owner's mappings
    store(rewind+4,0u);
    store(rewind+8,jump(continuation,tail.size()));
    check(!ready()); // the guest may patch before publishing the valid bit
    auto reject_resume=[&](std::string_view reason) {
        auto copy=pending;
        try { resume_scoped_chain(engine,mappings,paused,copy,descriptor); }
        catch (const std::runtime_error& error) {
            check(reason==error.what() && copy==pending);
            return;
        }
        throw std::runtime_error("invalid_resume_accepted");
    };
    reject_resume("scoped_rewind_pending");
    store(rewind+4,0x80000001u);
    invalid_rewind();
    store(rewind+4,0x80000000u);
    store(child,0u);
    invalid_rewind();
    store(child,words[0]);
    store(rewind+8,jump(child,8));
    reject_resume("invalid_scoped_rewind"); // prefix already executed
    store(rewind+8,jump(dcb,2));
    reject_resume("invalid_scoped_rewind"); // original parent already executed
    store(rewind+8,jump(continuation,tail.size()));
    check(ready());
    // Re-read the published jump and execute just the continuation. Neither
    // the two completed draws nor the earlier labels may be replayed.
    auto invalid_tail=tail;
    invalid_tail.back()=1; // invalid RELEASE_MEM at word 6 after the flip
    store(continuation,invalid_tail);
    auto failed=pending;
    const auto continuation_chain=resume_scoped_chain(engine,mappings,paused,failed,descriptor);
    check_failure(failed,continuation_chain);
    store(continuation,tail);
    auto resume=pending;
    auto resumed=resume_scoped_chain(engine,mappings,paused,resume,descriptor);
    check(resumed.continuation && !resumed.rewind && resume.commands.address==continuation);
    ScopedWriteSet tail_writes(engine,mappings,resume,descriptor);
    const auto flip=stage_scoped_chain(resume,resumed,tail_writes,[] {return tick+3;},
                                       [&](auto,auto&,auto,auto) {++draws;});
    check(draws==2 && flip.handle==5 && !flip.index && flip.argument==9 && tail_writes.size()==1);
    tail_writes.commit();
    engine.read(labels,bytes);
    check(std::bit_cast<std::array<uint64_t,6>>(bytes)==std::array<uint64_t,6>{
        0xffffffff00000000,tick+2,0xffffffff00000004,0xffffffff00000002,tick+1,2});
}
}
