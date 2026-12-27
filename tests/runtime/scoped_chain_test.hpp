#pragma once

#include "scoped_chain_sync.hpp"
#include "scoped_chain_draw.hpp"

namespace {
void test_chain_forwarding() {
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
