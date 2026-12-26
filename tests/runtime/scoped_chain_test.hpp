#pragma once

#include "scoped_chain_sync.hpp"

namespace {
void test_scoped_chain(cpu::Engine& engine, const services::ScopedMap& mappings,
                       auto store, auto snapshot, auto recapture) {
    constexpr auto child = descriptor + 80;
    constexpr auto jump = [](uint64_t target, uint32_t count) {
        return std::array<uint32_t,4>{0xc0023f00,lo(target),hi(target),0x2f300000 | count};
    };
    constexpr std::array<uint32_t,20> parent{
        0xc0004600,0x40f, 0xc0004600,0x410, 0xc0004600,0x407, 0xc0004200,0,
        0xc0065800,0,page>>8,0,lo(base>>8),hi(base>>8),0x19,0x2d388,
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
    reject(jump(base+page-8,4));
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

    engine.protect_gpu_readonly(base,page);
    std::array<uint32_t,184> terminal{0xc0b61000};
    store(child,terminal);
    auto captured = submit(parent);
    const auto root = captured.commands;
    const auto chain = resolve(captured);
    check(chain.parents.size()==1 && chain.parents.front()==root && captured.commands.address==child &&
          std::ranges::equal(captured.commands.words,terminal));
    store(child,0u);
    check(captured.commands.words.front()==terminal[0]);
    engine.protect_data(base,page,6);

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
    append({0xc0065800,0x80000000,page>>8,0,lo(base>>8),hi(base>>8),0x19,0x9000,
            0xc004105c,5,1,1,lo(payload),hi(payload),
            0xc0064900,0x04000528,0x60010000,lo(labels+32),hi(labels+32),0,0,0,
            0xc0064900,0x0630e528,0x40010000,lo(labels+40),hi(labels+40),1,0,0});
    check(words.size()==terminal.size());
    std::ranges::copy(words,terminal.begin());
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
                  std::ranges::equal(std::span(before).last(page-(labels-base)),
                                     std::span(after).last(page-(labels-base))));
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
}
}
