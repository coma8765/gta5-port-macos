#include "gpu/indexed_grid_proof.hpp"

#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

namespace {
struct Launch {
    std::vector<Word> groups{8,8,8}, local{256,1,1}, host{128,1,1};
    Word control = 0x41, multiplier = 1, subgroup = 32;
    bool full = false, limited = false;
    GridStep grid;

    explicit Launch(std::array<Word,3> threads = {256,1,1}) {
        const std::array<Word,10> commands{0xc0037600,0x207,threads[0],threads[1],threads[2],
            0xc0031500,8,8,8,0x41};
        auto queue = CommandReducer{}.reduce_indexed({commands,{}},0x10000);
        grid = std::get<GridStep>(queue.steps.at(0));
        local.assign(threads.begin(),threads.end());
    }

    IndexedGridLaunch plan() const {
        return indexed_grid_launch(grid,groups,local,host,control,multiplier,subgroup,full,limited);
    }
};

void launches() {
    const auto wide = Launch{}.plan();
    if (wide.threads_x != 128 || !wide.fits(32,128,128) || wide.fits(64,128,128) ||
        wide.fits(32,127,1024) || wide.fits(32,1024,127))
        throw std::runtime_error("invalid indexed launch limits");
    for (auto shape : {std::array<Word,3>{64,1,1},{8,8,1},{4,4,4}}) {
        Launch single(shape);
        single.host[0] = 32;
        const auto plan = single.plan();
        if (plan.threads_x != 32 || !plan.fits(32,32,32))
            throw std::runtime_error("single wave launch changed");
    }
    auto reject = [](const Launch& request,std::string_view why) {
        try { (void)request.plan(); }
        catch (const Error& e) {
            if (why == e.reason && e.offset == 5) return;
        }
        throw std::runtime_error("indexed grid launch rejection mismatch");
    };
    auto bad = [&](auto change,std::string_view why = "indexed_grid_identity") {
        Launch request;
        change(request);
        reject(request,why);
    };
    bad([](auto& r) { r.control = r.grid.control = 0x8041; });
    bad([](auto& r) { r.control = r.grid.control = 0x61; });
    bad([](auto& r) { r.control = 0x43; });
    bad([](auto& r) { r.groups[1]++; });
    bad([](auto& r) { r.multiplier = 2; });
    bad([](auto& r) { r.subgroup = 64; });
    bad([](auto& r) { r.full = true; });
    bad([](auto& r) { r.limited = true; });
    constexpr auto shape = "unsupported_grid_local_size";
    bad([](auto& r) { r.host = {32,1,1}; },shape);
    bad([](auto& r) { r.host = {64,2,1}; },shape);
    bad([](auto& r) { r.host.pop_back(); },shape);
    bad([](auto& r) { r.local = {64,1,1}; r.host[0]=32; },shape);
    bad([](auto& r) { r.local.push_back(1); },shape);
    Launch square({16,16,1});
    if (square.plan().threads_x != 128) throw std::runtime_error("wrong square launch");
    square.host[0] = 32;
    reject(square,shape);
    bad([](auto& r) { r.local={16,16,1}; },shape);
    reject(Launch({8,32,1}),shape);
    reject(Launch({16,8,2}),shape);
    reject(Launch({128,1,1}),shape);
    reject(Launch({0,1,1}),shape);
    Launch cap;
    cap.groups[0] = cap.grid.x = 4096;
    (void)cap.plan();
    cap.groups[0] = ++cap.grid.x;
    reject(cap,"unsupported_grid_size");
    bad([](auto& r) { r.groups[2] = r.grid.z = 0; },"unsupported_grid_size");
    bad([](auto& r) { r.groups[0] = r.grid.x = UINT32_MAX; },"unsupported_grid_size");
}

void conflict(IndexedGridHazards& history, const IndexedComputeBuffers& next,
              std::optional<IndexedComputeImage> image = {}) {
    try { history.validate(next,image,37); }
    catch (const Error& e) {
        if (std::string_view(e.reason) == "missing_indexed_acquire" && e.offset == 37) return;
    }
    throw std::runtime_error("indexed grid hazard missing");
}

IndexedComputeBuffers access(BufferRange r, bool read, bool write) {
    IndexedComputeBuffers b{};
    if (read) b.reads.push_back(r);
    if (write) b.writes.push_back(r);
    return b;
}
}

int main() {
    launches();
    IndexedGridHazards history;
    const auto read = access({0x20000,32},true,false);
    const auto write = access({0x20000,32},false,true);
    const auto both = access({0x20000,32},true,true);
    history.validate(read,{},0);
    history.validate(read,{},1);
    history.validate(access({0x20020,16},false,true),{},2); // adjacent
    conflict(history,write); // WAR, including non-adjacent dispatches
    conflict(history,access({0x1fffc,8},false,true));
    conflict(history,access({0x20024,4},true,false)); // RAW
    history.acquire();
    history.validate(both,{},3);
    conflict(history,read);
    conflict(history,write);
    history.acquire();
    history.validate(write,{},4);
    conflict(history,write); // WAW
    conflict(history,access({0x1fff0,64},true,false));

    IndexedComputeBuffers table{};
    table.eud = {0x20010,8};
    conflict(history,table);
    history.acquire();
    history.validate(table,{},5);
    history.validate(read,{},6);
    conflict(history,write);

    IndexedComputeImage image{};
    image.range = {0x20000,65536};
    conflict(history,{},image);
    history.acquire();
    history.validate({},image,7);
    conflict(history,table);
    conflict(history,{},image);
    conflict(history,access({0x2fffc,4},true,false));
    conflict(history,write);
    history.validate(access({0x30000,4},false,true),{},8);

    // A late conflict must not record any part of the rejected grid.
    auto rejected = access({0x40000,4},true,false);
    conflict(history,rejected,image);
    history.validate(access({0x40000,4},false,true),{},9);
    history.acquire();
    history.validate({},image,10);

    // Both color outputs and both key planes require visibility. A sampled
    // input participates in WAR even when no shader buffer references it.
    history.acquire();
    IndexedGridViews volumes{{},{{0x10000,64}},
        {{0x20000,65536},{0x30000,256},{0x40000,65536},{0x50000,256}}};
    history.validate({}, {},11,volumes);
    conflict(history,access({0x10000,4},false,true));
    for (auto r : volumes.writes) conflict(history,access({r.address+r.bytes-4,4},true,false));
    history.acquire();
    history.validate({}, {},12,volumes);

    IndexedDescriptorLayout layout{0,12,{8},{0},{}};
    std::array<Word,12> raw{1,2,3,4,5,6,7,8,9,10,11,12};
    auto data = std::span(reinterpret_cast<const uint8_t*>(raw.data()),sizeof(raw));
    const std::array<Snapshot,1> memory{{{0x60000,data}}};
    table.eud={0x60000,data.size()};
    std::array<Word,12> ordered{9,10,11,12,1,2,3,4,5,6,7,8};
    validate_grid_table(layout,table,memory,ordered,{},13);
    std::array<std::array<Word,4>,1> sampler{{{0x92,0xfff000,0x05000000,0}}};
    table.direct_samplers.push_back(sampler.front());
    validate_grid_table(layout,table,memory,ordered,sampler,13);
    sampler[0][3] ^= 1;
    try {
        validate_grid_table(layout,table,memory,ordered,sampler,13);
        return 1;
    } catch (const Error& e) {
        if (e.offset != 13 || std::string_view(e.reason) != "unverified_grid_sampler") throw;
    }
    auto reject = [&](auto flat, std::vector<bool> activity) {
        try { validate_grid_table(layout,table,memory,flat,{},13,activity); }
        catch (const Error& e) { if (e.offset==13) return; }
        throw std::runtime_error("invalid grid descriptor table accepted");
    };
    std::vector<bool> active(12,true);
    active[0]=false;
    reject(ordered,active);
    std::fill_n(ordered.begin(),4,0);
    reject(ordered,active);
    reject(ordered,{});
    std::fill_n(active.begin(),4,false);
    validate_grid_table(layout,table,memory,ordered,{},13,active);
    std::swap(ordered[4],ordered[8]);
    reject(ordered,active);
}
