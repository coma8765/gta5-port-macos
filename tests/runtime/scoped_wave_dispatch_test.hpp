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
}
}
