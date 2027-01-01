#include "scoped_sync.hpp"
#include "scoped_wave_memory.hpp"
#include "scoped_compute_queue_test.hpp"
#include "scoped_compute_submission_test.hpp"
#include "scoped_submit.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <stdexcept>
#include <string_view>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
constexpr uint64_t guest_page = 0x4000, slot = 0x100000, base = 0x9000000000;
constexpr uint64_t dcb = base + 0x100, descriptor = base + 0x400, labels = base + 0x800;
constexpr size_t nop = 32, dma = nop + 10, release = dma + 7, wait_tag = release + 8;
constexpr size_t acquire = wait_tag + 14;
constexpr uint64_t scratch = dcb + (nop + 2) * 4;
constexpr uint64_t tick = 0xabcdef12ffffffff, payload = 0xfedcba9876543210;
using Words = std::array<uint32_t, acquire + 8>;
static_assert(Words{}.size() == 79);

void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_sync_test_failed");
}

void gpu_alias_journal(cpu::Engine& engine) {
    constexpr uint64_t first = base + 2*guest_page, second = base + 4*guest_page;
    auto mappings = services::ScopedMap::automatic();
    engine.map(slot,guest_page,6);
    auto all = [](auto, auto) { return true; };
    auto map = [&](uint64_t address, uint64_t physical, uint32_t protection) {
        engine.write(slot,std::bit_cast<std::array<uint8_t,8>>(address));
        check(!mappings.map(engine,{.rdi=slot,.rsi=guest_page,.rdx=protection,
                                   .rcx=0x10,.r8=physical},all,all));
    };
    map(base,0,0x32);
    map(first,guest_page,0x30);
    const gpu::SubmissionCapture capture{gpu::Origin::live,1,1,0x100,{dcb,{0x80000000}}};
    engine.write(dcb,std::bit_cast<std::array<uint8_t,4>>(capture.commands.words.front()));
    using Bytes = std::array<uint8_t,8>;
    const Bytes value{1,2,3,4,5,6,7,8};
    auto read = [&](uint64_t at) { Bytes data; engine.read(at,data); return data; };
    auto journal = [&] { return ScopedWriteSet(engine,mappings,capture,descriptor); };
    auto reject = [&](std::string_view reason, auto action) {
        try { action(); }
        catch (const std::runtime_error& e) {
            if (reason != e.what()) throw;
            check(read(labels)==Bytes{} && read(first)==Bytes{} && read(second)==Bytes{});
            check(read(first+8)==Bytes{} && read(second+8)==Bytes{});
            return;
        }
        throw std::runtime_error("expected " + std::string(reason));
    };

    const auto prior = mappings;
    auto stale = journal();
    stale.stage(first,value);
    map(second,guest_page,0x30);
    reject("stale_scoped_mapping",[&] { stale.commit(); });
    ScopedWriteSet deferred(engine,mappings,capture,descriptor,nullptr,&prior);
    reject("stale_scoped_mapping",[&] { deferred.stage(first,value); });
    for (auto a : {first,second}) {
        const auto b = a==first ? second : first;
        auto conflict = [&](std::string_view reason, auto action) {
            auto j = journal();
            j.stage(labels,value);
            reject(reason,[&] { action(j); });
            reject("closed_scoped_write_set",[&] { j.commit(); });
        };
        conflict("scoped_write_physical_alias",[&](auto& j) {
            j.stage(a,value);
            j.stage(b+4,value);
        });
        Bytes input = value;
        conflict("scoped_write_physical_alias",[&](auto& j) {
            j.stage(a,value);
            j.read_ordered_image(b,input);
        });
        check(input == value); // No stale guest bytes reached the caller.
        conflict("scoped_write_input_alias",[&](auto& j) {
            j.read_ordered_image(a,input);
            j.stage(b,value);
        });
        conflict("scoped_write_physical_alias",[&](auto& j) {
            j.read_wave_range(a,input,true);
            j.protect_draw_input(b,4);
        });
    }

    // Disjoint bytes and exact same-view forwarding remain legal.
    auto good = journal();
    good.stage(first,value);
    Bytes forwarded{};
    good.read_ordered_image(first,forwarded);
    check(forwarded==value);
    good.stage(second+8,value);
    good.commit();
    check(read(second)==value && read(first+8)==value);
    auto inputs = journal();
    for (auto address : {first,second}) {
        Bytes source{};
        inputs.read_ordered_image(address,source);
        check(source==value);
    }
    inputs.commit();

    // A structured buffer spanning independent device views. Each view
    // also has an alias outside the destination.
    constexpr uint64_t slab=services::ScopedVm::base, peer=slab+16*guest_page;
    using ChainVm=ScopedWriteSet::ChainVm;
    services::ScopedVm combined, split;
    auto reserve = [&](auto& vm, uint64_t at, uint64_t bytes) {
        engine.write(slot,std::bit_cast<Bytes>(at));
        check(!vm.reserve(engine.memory(),slot,bytes,0x10,guest_page));
    };
    reserve(combined,slab,3*guest_page);
    auto stage = [&](ScopedWriteSet& batch, uint64_t at=services::ScopedVm::base, unsigned pages=3) {
        ScopedWaveMemory memory(batch);
        const std::array<uint32_t,4> dst{uint32_t(at),uint32_t(at>>32)|(16u<<16),
                                          uint32_t(pages*guest_page/16),(75u<<12)|0xfac};
        for (unsigned i=0;i<pages;++i) memory.store_buffer(dst,i*guest_page/16,{i+1,2,3,4});
        memory.stage();
    };
    for (unsigned i : {2,0,1}) {
        reserve(split,slab+i*guest_page,guest_page);
        map(slab+i*guest_page,(16+i)*guest_page,0x30);
        map(peer+i*guest_page,(16+i)*guest_page,0x30);
        engine.write(peer+i*guest_page+16,value);
    }
    // A rejected range must not publish even an earlier, unrelated label.
    auto refused = [&](std::string_view reason, auto action) {
        try { action(); }
        catch (const std::runtime_error& e) {
            if (reason!=e.what()) throw;
            check(read(labels)==Bytes{});
            for (unsigned i=0;i<3;++i) {
                check(read(peer+i*guest_page)==Bytes{} && read(peer+i*guest_page+8)==Bytes{});
                check(read(peer+i*guest_page+16)==value);
            }
            return;
        }
        throw std::runtime_error("expected " + std::string(reason));
    };
    constexpr auto invalid="invalid_scoped_write_target";
    auto bad_range = [&](const services::ScopedVm* vm, uint64_t at, unsigned pages, std::string_view reason) {
        ScopedWriteSet bad(engine,mappings,capture,descriptor,ChainVm{vm});
        bad.stage(labels,value);
        refused(reason,[&] { stage(bad,at,pages); });
    };
    bad_range(nullptr,slab,3,invalid);
    bad_range(&split,slab,3,invalid);
    // Reuse the first two physical pages so the same peer checks apply.
    constexpr auto hole=slab+4*guest_page;
    reserve(combined,hole,4*guest_page);
    map(hole,16*guest_page,0x30);
    map(hole+2*guest_page,17*guest_page,0x30);
    bad_range(&combined,hole,3,invalid);
    map(hole+guest_page,19*guest_page,3);
    bad_range(&combined,hole,3,invalid);
    check(read(hole+guest_page)==Bytes{} && read(hole+guest_page+8)==Bytes{});
    map(hole+3*guest_page,17*guest_page,0x30);
    bad_range(&combined,hole+2*guest_page,2,"scoped_write_physical_alias");

    // The buffer reservation does not authorize other split stores.
    constexpr auto tile=slab+32*guest_page;
    reserve(combined,tile,2*65536);
    for (unsigned i=0;i<2;++i) {
        engine.write(slot,std::bit_cast<Bytes>(tile+i*65536));
        check(!mappings.map(engine,{.rdi=slot,.rsi=65536,.rdx=0x30,.rcx=0x10,
                                    .r8=(8+i)*65536},all,all));
    }
    ScopedWriteSet fill(engine,mappings,capture,descriptor,ChainVm{&combined});
    refused("unowned_scoped_fill",[&] { fill.stage_strided_fill(tile,8192,16,value); });
    ScopedWriteSet image(engine,mappings,capture,descriptor,ChainVm{&combined});
    refused(invalid,[&] { image.stage_dense_image(tile,std::vector<uint8_t>(2*65536)); });

    // A split color plane and separate keys have one physical peer per
    // view. Neither the staged label nor either plane can publish early.
    constexpr auto keys=tile+2*65536, mirror=tile+4*65536;
    services::ScopedVm pair;
    reserve(pair,tile,2*65536+guest_page);
    for (unsigned i=0;i<2;++i) {
        engine.write(slot,std::bit_cast<Bytes>(mirror+i*65536));
        check(!mappings.map(engine,{.rdi=slot,.rsi=65536,.rdx=0x30,.rcx=0x10,
                                    .r8=(8+i)*65536},all,all));
    }
    map(keys,40*guest_page,0x30);
    map(mirror+2*65536,40*guest_page,0x30);
    const auto layout=gpu::rgba8_dcc_layout(tile,keys,256,128);
    auto prepare_dcc = [&](auto& j) {
        auto pixels=j.capture_chain_dcc(layout);
        check(pixels.size()==2*65536 && std::ranges::all_of(pixels,[](auto v) {return !v;}));
        std::ranges::copy(value,pixels.begin()+65536);
        j.finish_chain_dcc(tile,pixels);
    };
    auto reject_dcc = [&](std::string_view reason,auto action) {
        refused(reason,action);
        check(read(mirror)==Bytes{} && read(mirror+65536)==Bytes{} && read(mirror+2*65536)==Bytes{});
    };
    for (auto pin : {tile+65536,keys}) {
        const std::array<services::ScopedMap::Pin,2> slots{{{pin,65536},{tile+8*65536,65536}}};
        ScopedWriteSet display(engine,mappings,capture,descriptor,ChainVm{&pair});
        display.stage(labels,value);
        reject_dcc("scoped_chain_scanout_alias",[&] { display.capture_chain_dcc(layout,slots); });
        reject_dcc("closed_scoped_write_set",[&] { display.commit(); });
    }
    for (auto at : {keys,mirror+2*65536}) {
        ScopedWriteSet conflict(engine,mappings,capture,descriptor,ChainVm{&pair});
        conflict.capture_chain_dcc(layout);
        reject_dcc(at==keys ? "scoped_draw_read_after_write" : "scoped_write_physical_alias",
                   [&] { conflict.protect_draw_input(at,4); });
    }
    ScopedWriteSet missing(engine,mappings,capture,descriptor,ChainVm{&combined});
    reject_dcc(invalid,[&] { prepare_dcc(missing); });
    ScopedWriteSet partial(engine,mappings,capture,descriptor,ChainVm{&pair});
    partial.stage(keys,value);
    reject_dcc("partial_scoped_write_overlap",[&] { prepare_dcc(partial); });
    ScopedWriteSet unfinished(engine,mappings,capture,descriptor,ChainVm{&pair});
    unfinished.capture_chain_dcc(layout);
    reject_dcc("incomplete_scoped_attachment",[&] { unfinished.commit(); });
    auto expired=pair;
    ScopedWriteSet revoked(engine,mappings,capture,descriptor,ChainVm{&expired});
    prepare_dcc(revoked);
    check(!expired.munmap(tile,2*65536+guest_page));
    reject_dcc("stale_scoped_dcc_reservation",[&] { revoked.commit(); });
    for (auto at : {mirror+65536,mirror+2*65536}) {
        ScopedWriteSet changed(engine,mappings,capture,descriptor,ChainVm{&pair});
        changed.stage(labels,value);
        prepare_dcc(changed);
        engine.write(at+16,value);
        reject_dcc("stale_scoped_write_target",[&] { changed.commit(); });
        check(read(at+16)==value && read(mirror+65536)==Bytes{} && read(mirror+2*65536)==Bytes{});
        engine.write(at+16,Bytes{});
    }
    ScopedWriteSet publish(engine,mappings,capture,descriptor,ChainVm{&pair});
    prepare_dcc(publish);
    check(read(mirror+65536)==Bytes{} && read(mirror+2*65536)==Bytes{});
    publish.commit();
    check(read(mirror+65536)==value && read(mirror+2*65536)==std::bit_cast<Bytes>(UINT64_MAX));
    check(read(mirror+2*65536+4096)==Bytes{});

    // A typed dispatch clears all nine padded metadata blocks through
    // three device views. The guest bytes deliberately encode another clear.
    constexpr uint64_t color=slab+(4u<<20), meta=color+33*65536, alias=meta+4*guest_page;
    const auto large=gpu::rgba8_dcc_layout(color,meta,1,4097);
    check(large.color.bytes==33*65536 && large.keys.bytes==9*4096);
    reserve(pair,color,large.color.bytes+3*guest_page);
    engine.write(slot,std::bit_cast<Bytes>(color));
    check(!mappings.map(engine,{.rdi=slot,.rsi=large.color.bytes,.rdx=0x30,.rcx=0x10,.r8=4u<<20},all,all));
    for (unsigned i=0;i<3;++i) {
        map(meta+i*guest_page,(512+i)*guest_page,0x30);
        map(alias+i*guest_page,(512+i)*guest_page,0x30);
    }
    auto clear_metadata = [&](auto& j, uint32_t count, bool skip_last=false) {
        ScopedWaveMemory wave(j);
        const std::array<uint32_t,4> dst{uint32_t(meta),uint32_t(meta>>32)|(16u<<16),count,(75u<<12)|0xfac};
        constexpr uint32_t a=0x40404040;
        for (uint32_t i=0;i<count-skip_last;++i) wave.store_buffer(dst,i,{a,a,a,a});
        wave.stage();
    };
    const auto records=uint32_t(large.keys.bytes/16);
    ScopedWriteSet short_clear(engine,mappings,capture,descriptor,ChainVm{&pair});
    clear_metadata(short_clear,records-1);
    refused("scoped_write_input_alias",[&] { short_clear.capture_chain_dcc(large); });
    // Even matching guest bytes cannot complete a missing lane.
    const auto last=meta+large.keys.bytes-16;
    engine.write(last,std::vector<uint8_t>(16,0x40));
    ScopedWriteSet sparse(engine,mappings,capture,descriptor,ChainVm{&pair});
    clear_metadata(sparse,records,true);
    refused("scoped_write_input_alias",[&] { sparse.capture_chain_dcc(large); });
    engine.write(last,std::vector<uint8_t>(16));
    for (bool change : {true,false}) {
        ScopedWriteSet j(engine,mappings,capture,descriptor,ChainVm{&pair});
        clear_metadata(j,records);
        auto pixels=j.capture_chain_dcc(large);
        check(pixels[3]==255 && pixels.back()==255 && !pixels[0]);
        j.finish_chain_dcc(color,pixels);
        check(read(alias)==Bytes{} && read(color)==Bytes{});
        if (change) {
            engine.write(alias+large.keys.bytes-8,value);
            refused("stale_scoped_write_target",[&] { j.commit(); });
            check(read(alias)==Bytes{} && read(color)==Bytes{} && read(meta+large.keys.bytes-8)==value);
            engine.write(alias+large.keys.bytes-8,Bytes{});
        } else {
            j.commit();
            check(read(alias)==std::bit_cast<Bytes>(UINT64_MAX) && read(alias+large.keys.bytes)==Bytes{});
            check(read(color)==Bytes{0,0,0,255,0,0,0,255});
        }
    }
    ScopedWriteSet over(engine,mappings,capture,descriptor,ChainVm{&pair});
    refused("invalid_scoped_attachment",[&] {
        over.capture_chain_dcc(gpu::rgba8_dcc_layout(color,color+(64u<<20),4096,4096));
    });

    auto stale_parts = [&](std::string_view reason, auto change) {
        auto vm=combined;
        ScopedWriteSet pending(engine,mappings,capture,descriptor,ChainVm{&vm});
        pending.stage(labels,value);
        stage(pending);
        change(vm);
        refused(reason,[&] { pending.commit(); });
    };
    constexpr auto tail=peer+3*guest_page-8;
    stale_parts("stale_scoped_write_target",[&](auto&) { engine.write(tail,value); });
    check(read(tail)==value);
    stale_parts("stale_scoped_wave_reservation",[&](auto& vm) { check(!vm.munmap(slab,3*guest_page)); });
    stale_parts("stale_scoped_mapping",[&](auto&) { map(peer+4*guest_page,18*guest_page,0x30); });

    ScopedWriteSet batch(engine,mappings,capture,descriptor,ChainVm{&combined});
    stage(batch);
    check(batch.size()==3);
    for (unsigned i=0;i<3;++i) check(read(peer+i*guest_page)==Bytes{});
    batch.commit();
    check(read(tail)==value);
    for (unsigned i=0;i<3;++i) {
        check(read(peer+i*guest_page)==Bytes{uint8_t(i+1),0,0,0,2,0,0,0});
        check(read(peer+i*guest_page+16)==value);
    }
    // A view boundary may fall one record before the end of the buffer.
    constexpr auto edge=slab+guest_page-256;
    const std::array<uint32_t,4> dst{uint32_t(edge),uint32_t(edge>>32)|(16u<<16),17,(75u<<12)|0xfac};
    ScopedWriteSet clipped(engine,mappings,capture,descriptor,ChainVm{&combined});
    ScopedWaveMemory memory(clipped);
    memory.store_buffer(dst,0,{6,7,8,9});
    memory.store_buffer(dst,16,{7,8,9,10});
    memory.stage();
    check(clipped.size()==2);
    clipped.commit();
    check(read(peer+guest_page-256)==Bytes{6,0,0,0,7,0,0,0});
    check(read(peer+guest_page)==Bytes{7,0,0,0,8,0,0,0});
    check(read(peer+guest_page+16)==value);
}

constexpr uint32_t lo(uint64_t value) { return uint32_t(value); }
constexpr uint32_t hi(uint64_t value) { return uint32_t(value >> 32); }

// Keep the wait tag, WAIT_REG_MEM address and both producers in agreement
// even in the negative cases that move the whole scratch transaction.
constexpr Words mixed(uint64_t target = scratch) {
    return {
        0xc0064900, 0x06000528, 0x60000000, lo(labels), hi(labels), 0, 0, 0,
        0xc0064900, 0x06000528, 0x40000000, lo(labels+8), hi(labels+8), lo(payload), hi(payload), 0,
        0xc0064900, 0x06000528, 0x40000000, lo(labels+16), hi(labels+16), 1, 0, 0,
        0xc0064900, 0x06000528, 0x60000000, lo(labels+16), hi(labels+16), 0, 0, 0,
        0xc0081000, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0xc0055000, 0x40000000, 0, 0, lo(target), hi(target), 4,
        0xc0064900, 0x514, 0x20010000, lo(target), hi(target), 1, 0, 0,
        0xc0027904, 0x342, 0xc8010000 | hi(target), lo(target),
        0xc0053c00, 0x13, lo(target), hi(target), 1, UINT32_MAX, 0x19,
        0xc0017904, 0x342, 0xc8000000,
        0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x320
    };
}

// Observed packet controls with generated GPU addresses and label values.
// The event pairs take the place of one 8-word release, so the NOP starts
// at word 16. Both trailing releases are external to the command span.
constexpr uint64_t event_scratch = dcb + 16 * 4 + 8;
constexpr Words with_events(uint64_t target = event_scratch) {
    return {
        0xc0064900, 0x06000528, 0x60000000, lo(labels), hi(labels), 0, 0, 0,
        0xc0004600, 0x407, 0xc0004600, 0x410, 0xc0004600, 0x2e, 0xc0004600, 0x2c,
        0xc0081000, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0xc0055000, 0xc0000000, 0, 0, lo(target), hi(target), 4,
        0xc0064900, 0x06000514, 0x20000000, lo(target), hi(target), 1, 0, 0,
        0xc0027904, 0x342, 0xc8010000 | hi(target), lo(target),
        0xc0053c00, 0x06000013, lo(target), hi(target), 1, UINT32_MAX, 0x19,
        0xc0017904, 0x342, 0xc8000000,
        0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x1c3e1,
        0xc0064900, 0x06000528, 0x60000000, lo(labels+8), hi(labels+8), 0, 0, 0,
        0xc0064900, 0x06000528, 0x42000000, lo(labels+16), hi(labels+16), lo(payload), hi(payload), 0
    };
}

constexpr uint64_t blank_scratch = event_scratch + 6 * 4;
constexpr auto blank_stream() {
    constexpr auto events = with_events(blank_scratch);
    constexpr std::array<uint32_t, 6> blank{0xc004105c, 1, UINT32_MAX, 1, 0, 0};
    std::array<uint32_t, events.size() + blank.size()> result{};
    auto next = std::copy_n(events.begin(), 8, result.begin());
    next = std::copy(blank.begin(), blank.end(), next);
    std::copy(events.begin() + 8, events.end(), next);
    return result;
}
}

#include "scoped_bc3_test.hpp"
#include "scoped_bc3_sample_test.hpp"
#include "scoped_chain_test.hpp"
#include "scoped_wave_dispatch_test.hpp"
#include "scoped_wave_buffer_test.hpp"
#include "scoped_wave_dcc_store_test.hpp"
#include "scoped_triangle_test.hpp"
#include "scoped_effect_vertex_test.hpp"
#include "scoped_effect_pixel_test.hpp"
#include "scoped_vertex_reads_test.hpp"

int main() try {
    if (cpu::fexcore_primary_available()) gpu_alias_journal(*cpu::fexcore());
    compute_queue_tests::generated();
    compute_queue_tests::submission();
    test_wave_dcc_store();
    auto engine = cpu::unicorn();
    auto store = [&](uint64_t address, auto value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    engine->map(slot, guest_page, 6);
    engine->protect_data(slot, guest_page, 6);
    store(slot, base);
    services::ScopedMap mappings;
    auto all = [](uint64_t, uint64_t) { return true; };
    check(!mappings.map(*engine, {.rdi=slot, .rsi=guest_page, .rdx=0x32, .rcx=0x10}, all, all));
    auto snapshot = [&] {
        std::array<uint8_t, guest_page> bytes{};
        engine->read(base, bytes);
        return bytes;
    };
    unsigned samples = 0;
    auto recapture = [&] {
        constexpr uint64_t pc = 0x60000000;
        const auto ranges = runtime::read_submit_dcb(*engine, pc, {.rdi=descriptor});
        return runtime::snapshot_submission(engine->memory(), gpu::Origin::live, pc, 1, ranges);
    };
    auto prepare = [&](const auto& words, uint32_t count = 79) {
        samples = 0;
        store(labels, std::array<uint64_t, 3>{UINT64_MAX, UINT64_MAX, UINT64_MAX});
        store(dcb, words);
        store(descriptor, std::array<uint64_t, 2>{dcb, count});
        return recapture();
    };
    auto execute = [&](const gpu::SubmissionCapture& capture) {
        return execute_scoped_sync(*engine, mappings, capture, [&] { return tick + samples++; }, descriptor);
    };

    // Only the three external labels and one scratch dword may change.
    const auto capture = prepare(mixed());
    auto expected = snapshot();
    // Replacing the mapping owner while sampling a release invalidates
    // every staged label, including scratch writes in the command stream.
    auto owners = mappings;
    try {
        execute_scoped_sync(*engine, owners, capture, [&] {
            owners = services::ScopedMap{};
            return tick;
        }, descriptor);
        throw std::logic_error("published stale release");
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "stale_scoped_mapping" && snapshot() == expected);
    }
    auto expect = [&](uint64_t address, auto value) {
        const auto bytes = std::bit_cast<std::array<uint8_t, sizeof(value)>>(value);
        std::copy(bytes.begin(), bytes.end(), expected.begin() + (address - base));
    };
    expect(labels, tick);
    expect(labels + 8, payload);
    expect(labels + 16, tick + 1);
    expect(scratch, uint32_t{1});
    const auto result = execute(capture);
    check(!result.interrupt && result.releases == 5 && result.dma == 1 && result.waits == 1 && result.acquires == 1);
    check(samples == 2 && snapshot() == expected && std::ranges::equal(capture.commands.words, mixed()));

    // The original snapshot is now stale. Resubmission must read back
    // the exact live prefix, including the previous scratch release.
    bool stale_rejected = false;
    try { execute(capture); }
    catch (const std::runtime_error& error) {
        stale_rejected = std::string_view(error.what()) == "stale_scoped_commands";
    }
    check(stale_rejected && samples == 2 && snapshot() == expected);
    const auto fresh = recapture();
    check(fresh.commands.words[nop + 2] == 1);
    const auto replayed = execute(fresh);
    expect(labels, tick + 2);
    expect(labels + 16, tick + 3);
    check(!replayed.interrupt && replayed.dma == 1 && replayed.releases == 5 &&
          replayed.waits == 1 && replayed.acquires == 1 && samples == 4 && snapshot() == expected);

    const auto events = prepare(with_events());
    expected = snapshot();
    expect(labels, tick);
    expect(labels + 8, tick + 1);
    expect(labels + 16, payload);
    expect(event_scratch, uint32_t{1});
    const auto completed = execute(events);
    check(!completed.blank_flip && completed.interrupt && completed.releases == 4 && completed.dma == 1 &&
          completed.waits == 1 && completed.acquires == 1);
    check(samples == 2 && snapshot() == expected && std::ranges::equal(events.commands.words, with_events()));

    // A blank flip has no surface. Only the normal sync writes may retire.
    constexpr auto blank = blank_stream();
    auto execute_blank = [&](const gpu::SubmissionCapture& input, uint32_t handle) {
        return execute_scoped_sync(*engine, mappings, input, [&] { return tick + samples++; },
                                   descriptor, handle);
    };
    const auto graphics = prepare(blank, blank.size());
    expected = snapshot();
    try {
        execute_scoped_sync(*engine, mappings, graphics, [&] { return tick + samples++; },
                            descriptor, 1, [] { throw std::runtime_error("video_flip_event_limit"); });
        throw std::logic_error("blank flip ignored event capacity");
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "video_flip_event_limit" && !samples && snapshot() == expected);
    }
    expect(labels, tick);
    expect(labels + 8, tick + 1);
    expect(labels + 16, payload);
    expect(blank_scratch, uint32_t{1});
    const auto blanked = execute_blank(graphics, 1);
    check(blanked.blank_flip && blanked.interrupt && blanked.releases == 4 && blanked.dma == 1 &&
          blanked.waits == 1 && blanked.acquires == 1 && samples == 2 && snapshot() == expected);
    auto reject_blank = [&](auto words, uint32_t handle = 1, uint32_t queue = 1) {
        auto candidate = prepare(words, words.size());
        candidate.queue_id = queue;
        const auto original = snapshot();
        try { execute_blank(candidate, handle); }
        catch (const std::runtime_error& error) {
            check(std::string_view(error.what()) == "unsupported_scoped_submission" &&
                  !samples && snapshot() == original);
            return;
        }
        throw std::runtime_error("invalid blank flip accepted");
    };
    reject_blank(blank, 0);
    reject_blank(blank, 2);
    reject_blank(blank, 1, compute_begin + 1);
    for (auto index : {8, 9, 10, 11, 12, 13}) {
        auto bad = blank;
        bad[index] ^= 1;
        reject_blank(bad);
    }
    auto real_surface = blank;
    real_surface[10] = 0;
    reject_blank(real_surface);
    auto duplicate = blank;
    std::copy_n(blank.begin() + 8, 6, duplicate.begin() + 14); // Replace three events.
    reject_blank(duplicate);
    auto misplaced = blank;
    std::rotate(misplaced.begin(), misplaced.begin() + 8, misplaced.begin() + 14);
    reject_blank(misplaced);
    auto missing_interrupt = blank;
    missing_interrupt[blank.size() - 6] = 0x40000000;
    reject_blank(missing_interrupt);
    for (auto index : {2u, 71u}) {
        auto immediate = blank;
        immediate[index] = 0x40000000;
        reject_blank(immediate);
    }

    // An interrupting release needs no preceding scratch sequence.
    Words terminal{};
    constexpr auto stream = with_events();
    std::copy_n(stream.begin() + 71, 8, terminal.begin());
    const auto single = prepare(terminal, 8);
    expected = snapshot();
    expect(labels + 16, payload);
    const auto eop = execute(single);
    check(eop.interrupt && eop.releases == 1 && !eop.dma && !eop.waits && !eop.acquires &&
          !samples && snapshot() == expected);
    std::copy_n(stream.begin() + 63, 16, terminal.begin());
    auto pair = prepare(terminal, 16);
    pair.queue_id = compute_begin + 1;
    expected = snapshot();
    expect(labels + 8, tick);
    expect(labels + 16, payload);
    const auto compute = execute(pair);
    check(compute.interrupt && compute.releases == 2 && !compute.dma && !compute.waits &&
          !compute.acquires && samples == 1 && snapshot() == expected);

    auto reject = [&](Words words, std::string_view reason, uint32_t count = 79, bool stale = false) {
        const auto candidate = prepare(words, count);
        if (stale) store(dcb + 13 * 4, 0x89abcdefu);
        const auto before = snapshot();
        try { execute(candidate); }
        catch (const std::runtime_error& error) {
            check(reason == error.what() && !samples && snapshot() == before);
            return;
        }
        throw std::runtime_error("invalid scoped sync accepted");
    };
    reject(terminal, "unsupported_scoped_submission", 8); // No EOP.
    reject(terminal, "stale_scoped_commands", 16, true);
    auto invalid = terminal;
    invalid[15] = 1;
    reject(invalid, "unsupported_scoped_submission", 16);
    invalid = terminal;
    invalid[11] = invalid[12] = 0;
    reject(invalid, "unsupported_scoped_submission", 16);
    invalid = terminal;
    invalid[11] = lo(descriptor);
    reject(invalid, "invalid_scoped_release_target", 16);
    invalid = terminal;
    std::swap_ranges(invalid.begin(), invalid.begin() + 8, invalid.begin() + 8);
    reject(invalid, "unsupported_scoped_submission", 16);
    auto contaminated = mixed();
    contaminated[nop + 2] = 2;
    reject(contaminated, "unsupported_scoped_submission");
    contaminated[nop + 2] = 1;
    contaminated[nop + 3] = 1;
    reject(contaminated, "unsupported_scoped_submission");
    contaminated[nop + 2] = 0;
    reject(contaminated, "unsupported_scoped_submission");
    reject(mixed(), "stale_scoped_commands", 79, true);
    reject(mixed(), "unsupported_scoped_submission", 78);
    for (auto address : {dcb + 8, descriptor + 8, scratch}) {
        auto words = mixed();
        words[11] = lo(address);
        words[12] = hi(address);
        reject(words, "invalid_scoped_release_target");
    }
    for (auto address : {dcb + nop * 4, dcb + dma * 4, descriptor + 8})
        reject(mixed(address), "invalid_scoped_release_target");
    for (auto index : {dma, release, wait_tag, wait_tag + 3, wait_tag + 6, wait_tag + 13, acquire}) {
        auto words = mixed();
        words[index] ^= 1;
        reject(words, "unsupported_scoped_submission");
    }
    auto mismatch = mixed();
    mismatch[wait_tag + 8] = 0; // Matches the original bytes, but not the preceding release.
    reject(mismatch, "unsatisfied_scoped_wait");
    auto event_mismatch = with_events();
    event_mismatch[41 + 8] = 0;
    reject(event_mismatch, "unsatisfied_scoped_wait");
    for (auto index : {9, 11, 13, 15, 78}) {
        auto words = with_events();
        words[index] = UINT32_MAX; // Unknown event or invalid interrupt context.
        reject(words, "unsupported_scoped_submission");
    }
    auto early_interrupt = with_events();
    std::swap_ranges(early_interrupt.begin() + 63, early_interrupt.begin() + 71, early_interrupt.begin() + 71);
    reject(early_interrupt, "unsupported_scoped_submission");
    auto late_alias = with_events();
    late_alias[71 + 3] = lo(descriptor);
    late_alias[71 + 4] = hi(descriptor);
    reject(late_alias, "invalid_scoped_release_target");

    // Rotate whole packets so every individual encoding stays well formed.
    auto reordered = mixed();
    std::rotate(reordered.begin() + dma, reordered.begin() + release, reordered.begin() + wait_tag);
    reject(reordered, "unsupported_scoped_submission");

    // A store may report failure after modifying memory. Exercise both widths
    // and the duplicate scratch address, including the failing write in undo.
    namespace detail = runtime::live_profile::scoped_detail;
    constexpr uint32_t old_word = 0x12345678;
    store(scratch, std::array<uint32_t, 2>{old_word, 0x1234abcd});
    const auto before = snapshot();
    const auto old_label = std::bit_cast<detail::ReleaseBytes>(UINT64_MAX);
    const auto old_scratch = std::bit_cast<detail::ReleaseBytes>(uint64_t{old_word});
    const std::array writes{
        detail::ReleaseWrite{labels, payload, old_label, false},
        detail::ReleaseWrite{scratch, 0, old_scratch, false},
        detail::ReleaseWrite{scratch, 1, old_scratch, false},
    };
    for (bool throws : {false, true}) {
        unsigned calls = 0;
        bool rejected = false;
        try {
            detail::publish_scoped_sync(writes, dcb, sizeof(Words), [&](uint64_t address, auto data) {
                check(data.size() == (address == scratch ? 4u : 8u));
                const auto status = engine->memory().write(address, data);
                if (++calls == 3) {
                    if (throws) throw std::runtime_error("injected_sync_error");
                    return cpu::CopyResult::protected_access;
                }
                return status;
            });
        } catch (const std::runtime_error& error) {
            rejected = std::string_view(error.what()) ==
                       (throws ? "injected_sync_error" : "scoped_release_write_failed");
        }
        check(rejected && calls == 6 && snapshot() == before);
    }
    test_chain_forwarding();
    test_scoped_bc3();
    test_scoped_sample_pixel();
    test_bc3_sample_draw();
    test_scoped_triangle();
    test_scoped_effect_vertex();
    test_scoped_effect_pixel();
    test_scoped_vertex_reads();
    test_scoped_effect_raster();
    test_scoped_chain(*engine,mappings,store,snapshot,recapture);
    test_wave_dispatch(*engine,mappings,store,snapshot);
    test_wave_buffer(*engine,mappings,store,snapshot);
    check(!engine->began_execution());
    return 0;
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
