#pragma once
#include "scoped_wave_dispatch.hpp"

namespace {
// A generated two-slice fill. Load a descriptor through s[0:1], select
// the slice from group ID Z and address each pixel by its local XY.
void test_wave_dispatch(cpu::Engine& engine, const services::ScopedMap& mappings, auto store, auto snapshot) {
    constexpr uint64_t table = base + 0x1000, code = base + 0x1800, image = base + 0x2000;
    constexpr std::array<uint32_t,5> dispatch{0xc0031500, 1, 1, 2, 0x41};
    constexpr auto mov = [](unsigned dst, unsigned src) { return 0x7e000200u | (dst<<17) | src; };
    constexpr std::array<uint32_t,11> program{
        0xf40c0200,0xfa000000, // s_load_dwordx8 s[8:15], s[0:1], 0
        0xbf8cc07f, mov(2,4), mov(3,242), mov(4,128), mov(5,128), mov(6,242),
        0xf0200f10, 0x20300, 0xbf810000};
    constexpr std::array<uint32_t,8> view{uint32_t(image>>8),
        (3u<<30) | (56u<<20) | uint32_t(image>>40), 1u | (7u<<14), 0xa0000fac, 1,0,0,0};
    store(dcb, dispatch);
    store(code, program);
    store(table, view);
    std::array<uint8_t,4096> data;
    data.fill(0x39);
    store(image, data);
    gpu::SubmissionCapture capture{gpu::Origin::live,1,1,0x8100000,
        {dcb,{dispatch.begin(),dispatch.end()}}};
    auto bytes = std::bit_cast<std::array<uint8_t,sizeof(program)>>(program);
    capture.resources.push_back({code,{bytes.begin(),bytes.end()}});
    ScopedDispatchState state{};
    state.threads = {8,8,1};
    state.resource2 = 0xb84;
    state.user[0] = lo(table);
    state.user[1] = hi(table);
    state.present[0] = state.present[1] = true;
    std::copy(program.begin(), program.end(), state.code.begin());
    const ScopedWaveProgram binding{uint32_t(code >> 8), uint32_t(code >> 40), 0};
    auto reject = [&](const ScopedDispatchState& bad, auto expected, bool earlier = false) {
        const auto before = snapshot();
        ScopedWriteSet journal(engine,mappings,capture,descriptor);
        if (earlier) journal.stage(table, std::array<uint8_t,4>{});
        try { stage_chain_dispatch(capture,bad,binding,journal); }
        catch (const std::runtime_error& e) {
            check(expected == std::string_view(e.what()) && snapshot() == before);
            return;
        }
        throw std::runtime_error("accepted_invalid_scoped_wave");
    };
    auto bad = state;
    bad.present[1] = false;
    reject(bad, "unsupported_scoped_wave_abi");
    bad = state;
    bad.threads[0] = 9;
    reject(bad, "invalid_scoped_wave_grid");
    reject(state, "scoped_draw_read_after_write", true);
    {
        ScopedWriteSet pending(engine,mappings,capture,descriptor);
        ScopedWaveMemory memory(pending);
        std::array<uint32_t,4> pixel{};
        for (unsigned n = 0; n < 2; ++n)
            memory.image(true,view,std::array<uint32_t,3>{8,1,0},15,pixel);
        memory.stage();
        check(!pending.size()); // discarded OOB stores do not collide
        memory.image(true,view,std::array<uint32_t,3>{7,7,1},15,pixel);
        bool raced = false;
        try { memory.image(true,view,std::array<uint32_t,3>{7,7,1},15,pixel); }
        catch (const std::runtime_error& e) {
            raced = std::string_view(e.what()) == "unsupported_scoped_wave_scatter";
        }
        check(raced && !pending.size());
    }
    const auto before = snapshot();
    ScopedWriteSet journal(engine,mappings,capture,descriptor);
    stage_chain_dispatch(capture,state,binding,journal);
    check(journal.size() == 1 && snapshot() == before);
    journal.commit();
    for (unsigned y = 0; y < 16; ++y)
        for (unsigned x = 0; x < 8; ++x) {
            const auto at = 256*y + x*4;
            data[at] = data[at+3] = 255;
            data[at+1] = data[at+2] = 0;
        }
    auto expected = before;
    std::copy(data.begin(),data.end(),expected.begin()+(image-base));
    check(snapshot() == expected);

    // A warm entry stages every store, even if the first evaluation wrote
    // identical bytes. Guest changes between texels are never cached writes.
    ScopedWaveCache cache;
    auto dispatch_cached = [&](const auto& inputs, const auto& owners) {
        ScopedWriteSet next(engine,owners,capture,descriptor);
        stage_chain_dispatch(capture,inputs,binding,next,&cache);
        check(next.size() == 1);
        next.commit();
    };
    dispatch_cached(state,mappings);
    check(!cache.hits());
    auto changed = data;
    changed[0] = 0;
    changed[32] = 0x76;
    store(image,changed);
    dispatch_cached(state,mappings);
    expected[image-base+32] = 0x76;
    check(cache.hits() == 1 && snapshot() == expected);
    dispatch_cached(state,mappings);
    check(cache.hits() == 2 && snapshot() == expected);

    // A smaller grid leaves the second slice intact. A changed scalar
    // descriptor narrows the output to the first four pixels of each row.
    capture.commands.words[3] = 1;
    store(dcb,std::array<uint32_t,5>{0xc0031500,1,1,1,0x41});
    changed.fill(0x69);
    store(image,changed);
    dispatch_cached(state,mappings);
    check(cache.hits() == 2 && snapshot()[image-base+2048] == 0x69);
    auto narrow = view;
    narrow[2] &= ~1u;
    store(table,narrow);
    store(image,changed);
    dispatch_cached(state,mappings);
    check(cache.hits() == 2 && snapshot()[image-base+16] == 0x69);
    changed.fill(0x33);
    store(image,changed);
    dispatch_cached(state,mappings);
    auto partial = snapshot();
    check(cache.hits() == 3 && partial[image-base] == 255 &&
          partial[image-base+16] == 0x33 && partial[image-base+2048] == 0x33);
    auto modified = program;
    modified[4] = mov(3,128);
    auto modified_bytes = std::bit_cast<std::array<uint8_t,sizeof(modified)>>(modified);
    capture.resources[0].bytes.assign(modified_bytes.begin(),modified_bytes.end());
    store(code,modified);
    std::copy(modified.begin(),modified.end(),state.code.begin());
    dispatch_cached(state,mappings);
    check(cache.hits() == 3 && snapshot()[image-base] == 0);

    // Add a real read-only image dependency on a separately owned page.
    // Revoke it on a hit, then redirect the descriptor to another valid
    // input. A mismatch must stop traversal before visiting the old page.
    constexpr uint64_t external = base + guest_page;
    auto extended = mappings;
    store(slot,external);
    auto all = [](uint64_t,uint64_t) { return true; };
    check(!extended.map(engine,{.rdi=slot,.rsi=guest_page,.rdx=0x32,.rcx=0x10,.r8=guest_page},all,all));
    const std::array<uint32_t,10> copy_program{
        0xf4100200,0xfa000000, // s[8:23] = output, input
        0xf0000f08,0x40400,   // image_load v[4:7], v[0:1], s[16:23]
        mov(2,4),0xf0200f10,0x20400,0xbf810000,0,0};
    const auto copy_bytes = std::bit_cast<std::array<uint8_t,sizeof(copy_program)>>(copy_program);
    capture.resources[0].bytes.assign(copy_bytes.begin(),copy_bytes.end());
    store(code,copy_program);
    state.code.fill(0);
    std::copy(copy_program.begin(),copy_program.end(),state.code.begin());
    auto read_view = view;
    read_view[0] = uint32_t(external>>8);
    read_view[3] = 0x90000fac;
    read_view[4] = 0;
    store(table+32,read_view);
    store(external,uint32_t{0x11223344});
    dispatch_cached(state,extended);
    check(cache.hits() == 3 && snapshot()[image-base] == 0x44);
    dispatch_cached(state,extended);
    check(cache.hits() == 4);
    store(external,uint32_t{0x12345678});
    dispatch_cached(state,extended);
    check(cache.hits() == 4 && snapshot()[image-base] == 0x78);
    const auto previous = snapshot();
    bool unavailable = false;
    try { dispatch_cached(state,mappings); }
    catch (const std::runtime_error& e) {
        unavailable = std::string_view(e.what()) == "invalid_scoped_draw_input";
    }
    check(unavailable && cache.hits() == 4 && snapshot() == previous);
    read_view[0] = uint32_t((base+0x3000)>>8);
    store(table+32,read_view);
    store(base+0x3000,uint32_t{0x21436587});
    dispatch_cached(state,mappings);
    check(cache.hits() == 4 && snapshot()[image-base] == 0x87);
}
}
