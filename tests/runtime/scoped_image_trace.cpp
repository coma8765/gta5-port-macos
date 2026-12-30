#include "scoped_image_copy.hpp"

#include <iostream>

using namespace ps5;
using namespace ps5::runtime::live_profile;

static void check(bool ok, int line=__builtin_LINE()) {
    if (!ok) throw std::runtime_error("image trace check " + std::to_string(line));
}

// Synthetic mappings only. Exercise the production journal, including the
// distinction between adjacent readable tiles and a single owner.
int main(int argc, char** argv) try {
    check(argc==2);
    constexpr uint64_t slot=0x100000, base=services::ScopedVm::base;
    constexpr size_t tile=65536, extent=2*tile, page=services::ScopedVm::page;
    constexpr uint64_t color=base+2*tile, keys=base+4*tile, split=base+10*tile;
    constexpr uint64_t cpu_only=base+14*tile, subtile=base+17*tile;
    auto engine=cpu::unicorn();
    engine->map(slot,page,6);
    engine->protect_data(slot,page,6);
    services::ScopedMap mappings;
    services::ScopedVm vm;
    auto put=[&](uint64_t at) { engine->write(slot,std::bit_cast<std::array<uint8_t,8>>(at)); };
    put(base);
    check(!vm.reserve(engine->memory(),slot,20*tile,0x10,tile));
    auto map=[&](uint64_t at, size_t n, unsigned prot=0x32) {
        put(at);
        check(!mappings.map(*engine,{.rdi=slot,.rsi=n,.rdx=prot,.rcx=0x10,.r8=at-base},
                            [&](auto a,auto b){return vm.contains(a,b);},[](auto,auto){return true;}));
    };
    map(base,9*tile);
    map(split+tile,tile);
    map(split,tile);
    map(split+3*tile,tile);
    map(cpu_only,extent,2);
    map(subtile,page);
    map(subtile+page,extent-page);

    const std::array<uint32_t,11> draw{
        0xc0002f00,1,0xc0017a00,0x20000243,0x400,0xc0042700,3,0x8000,0,3,0};
    engine->write(base,std::bit_cast<std::array<uint8_t,44>>(draw));
    gpu::SubmissionCapture capture{gpu::Origin::live,1,0,0x100,{base,{draw.begin(),draw.end()}},{},{},{}};
    auto run=[&](auto action, bool reject, bool reserved=true, bool all=false) {
        ++capture.sequence;
        ScopedWriteSet journal(*engine,mappings,capture,base+tile+512,reserved ? &vm : nullptr);
        journal.trace_inputs(argv[1],capture,1,0,all);
        try { action(journal); }
        catch (const std::runtime_error& e) {
            if (!reject || std::string_view(e.what())!="invalid_scoped_image_input") throw;
            return;
        }
        check(!reject);
    };
    std::vector<uint8_t> data(extent);
    run([&](auto& j){ j.protect_image(base,4); },true);
    run([&](auto& j){
        j.stage(base+512,std::array<uint8_t,4>{9});
        j.pin_array({3,0,{uint32_t(color>>8),0x03200000,0,0xd0900fac,1,0x700000,0,0}},{});
    },true);
    run([&](auto& j){ j.read_ordered_image(cpu_only,data); },true);
    run([&](auto& j){ j.read_ordered_image(split,data); },true);
    run([&](auto& j){ j.read_copy_slice(split+4,std::span(data).subspan(4),0); },true);
    run([&](auto& j){
        const ScopedDccCopy op{{{cpu_only,extent},{keys,extent/256}},
            {{base+5*tile,extent},{base+7*tile,extent/256}},0,tile,tile,extent};
        size_t budget=extent+extent/256;
        stage_dcc_copy(j,mappings,op,budget,0);
    },true);
    auto layout=[&](uint64_t at){ return gpu::rgb10a2_dcc_layout(at,keys,256,128); };
    run([&](auto& j){ auto d=layout(color); --d.keys.bytes; j.read_dcc_sample(d); },true);
    for (auto at : {base,subtile,split+2*tile,split+tile,split})
        run([&](auto& j){ j.read_dcc_sample(layout(at)); },true,at!=split);
    // Successful jobs are discarded by default. Retain one on request.
    run([&](auto& j){ j.read_copy_slice(split,data,0); },false);
    run([&](auto& j){
        j.read_ordered_image(color,data);
        check(j.read_dcc_sample(layout(split)).size()==extent);
        j.commit();
    },false,true,true);
    std::array<uint8_t,4> label{};
    engine->read(base+512,label);
    check(label==std::array<uint8_t,4>{});
    return 0;
} catch (const gpu::Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return std::string_view(e.what())=="unicorn_host_cache_unavailable" ? 77 : 1;
}
