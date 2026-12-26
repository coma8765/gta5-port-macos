#include "scoped_offscreen.hpp"
#include "scoped_live.hpp"
#include <fstream>

using namespace ps5;
using namespace ps5::runtime::live_profile;
namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_offscreen_commit_mismatch");
}

void replay_clock() {
    using namespace std::chrono_literals;
    using services::Counter;
    constexpr auto hz = Counter::frequency();
    const Counter::Time start{10s};
    Counter guest(start);
    ScopedShaderRequests requests{{},{},start+60s,guest};
    auto time = start+1s;
    unsigned samples = 0, renders = 0, deferrals = 0;
    requests.defer_counter_waits = [&](auto begin, auto end) {
        check(begin == start+1s && end == start+6s);
        ++deferrals;
    };
    auto now = [&] { ++samples; return time; };
    const gpu::Resource expected{0x4000,{1,2,3,4}};
    auto render = [&] { ++renders; time += 5s; return expected; };
    check(guest.read(time) == hz);
    check(scoped_host_replay(&requests,render,now) == expected);
    check(samples == 2 && renders == 1 && guest.read(time) == hz);
    time += 2s;
    check(guest.read(time) == 3*hz);
    check(scoped_host_replay(nullptr,render,now) == expected);
    check(samples == 2 && renders == 2 && guest.read(time) == 8*hz);
    bool failed = false;
    try {
        (void)scoped_host_replay(&requests,[&]() -> gpu::Resource {
            ++renders;
            time += 4s;
            throw std::runtime_error("replay_failed");
        },now);
    } catch (const std::runtime_error& e) {
        failed = std::string_view(e.what()) == "replay_failed";
    }
    check(failed && renders == 3 && samples == 3 && guest.read(time) == 12*hz);
    check(requests.completed == 0 && deferrals == 1);
}
}

int main() try {
    replay_clock();
    for (int mode=0; mode<5; ++mode) {
        namespace fs = std::filesystem;
        using namespace std::chrono;
        char temp[] = "/tmp/request-test-XXXXXX";
        check(mkdtemp(temp) != nullptr);
        const fs::path root(temp);
        const auto dir = root/"requests";
        gpu::create_shader_requests(dir);
        std::stop_source cancel;
        const auto deadline = steady_clock::now()+seconds(mode==4 ? 0 : 3);
        const auto start = steady_clock::now();
        services::Counter guest(start), control(start);
        ScopedShaderRequests requests{dir,cancel.get_token(),deadline,guest};
        const auto identity = gpu::indexed_identity(std::array<uint8_t,2>{1,2},std::array<uint8_t,2>{3,4});
        const auto pack = root/scoped_shader_key(identity);
        const auto request = dir/pack.filename();
        if (mode==3) cancel.request_stop();
        std::jthread worker([&](std::stop_token stop) {
            if (mode>=3) return;
            while (!fs::exists(request/"request.ready")) {
                if (stop.stop_requested() || steady_clock::now() >= deadline) return;
                std::this_thread::sleep_for(milliseconds(1));
            }
            std::string counts;
            std::getline(std::ifstream(request/"request.ready"),counts);
            if (counts!="2 3" || fs::file_size(request/"frame.ps5s")!=2 ||
                fs::file_size(request/"ranges.bin")!=2) return;
            if (mode==0) fs::create_directory(pack);
            std::ofstream(request/(mode==1 ? "export.failed" : "export.ready"));
        });
        std::string error;
        try { requests.prepare(pack,identity,true,2,3); }
        catch (const std::runtime_error& e) { error=e.what(); }
        worker.join();
        check(error==std::array{"","realtime_export_failed","missing_indexed_export","cancelled","realtime_export_timeout"}[mode]);
        const auto sample = steady_clock::now();
        check(mode == 0 ? guest.read(sample) < control.read(sample) : guest.read(sample) == control.read(sample));
        check(requests.completed == (mode==0 ? 1u : 0u));
        check(mode<3 || !fs::exists(request));
        fs::remove_all(root);
    }
    for (bool extended : {false,true}) {
        char root[] = "/tmp/pack-test-XXXXXX";
        check(mkdtemp(root) != nullptr);
        const std::filesystem::path dir = std::filesystem::path(root) / "pack-input";
        const std::vector<uint8_t> frame{0,1,2,3}, ranges{9,8,7};
        const auto identity = extended ? gpu::indexed_identity(frame,ranges) : frame;
        save_pack_input(dir,identity,extended);
        bool rejected = false;
        try { save_pack_input(dir,ranges,false); }
        catch (const std::runtime_error&) { rejected = true; }
        check(rejected);
        auto read = [&](const char* name) {
            std::ifstream f(dir/name,std::ios::binary);
            return std::vector<uint8_t>(std::istreambuf_iterator<char>(f),{});
        };
        check(read("frame.ps5s")==frame);
        check(std::filesystem::exists(dir/"ranges.bin")==extended);
        if (extended) check(read("ranges.bin")==ranges);
        std::filesystem::remove_all(root);
    }
    const std::array<uint32_t,5> draw{0xc0033500,6,0,6,0};
    check(offscreen_indexed(draw));
    std::array<uint32_t,5> dispatch{0xc0031500,2,1,1,0x41};
    check(offscreen_indexed(dispatch));
    check(!offscreen_indexed(std::span(dispatch).first(4)));
    check(!offscreen_indexed(std::array<uint32_t,2>{0xc0001000,0xc0031500}));
    check(!offscreen_indexed(std::span(draw).first(4)));
    check(!offscreen_indexed(std::array<uint32_t,2>{0xc0001000,0xc0033500}));
    std::vector<uint32_t> sequence(draw.begin(),draw.end());
    sequence.insert(sequence.end(),{0xc0021018,1,0,0});
    check(!offscreen_indexed(sequence));
    auto mixed = sequence;
    mixed.insert(mixed.begin(),dispatch.begin(),dispatch.end());
    check(offscreen_indexed(mixed) && !direct_indexed_display(mixed));
    check(!offscreen_indexed(std::span(mixed).first(mixed.size()-1)));
    auto legacy = sequence;
    legacy.insert(legacy.begin()+draw.size(),dispatch.begin(),dispatch.end());
    check(!offscreen_indexed(legacy));
    sequence.insert(sequence.begin(),{0xc004105c,1,0,1,0,0});
    check(!offscreen_indexed(std::span(sequence).first(11)));
    std::vector<uint32_t> chain(draw.begin(),draw.end());
    chain.insert(chain.end(),{0xc00c3f00,1,0,0,0,0,0,0,0x2000,0,12,0,0,0,0xc0021018,1,0,0});
    check(offscreen_indexed(chain));
    auto compute_root = chain;
    std::ranges::copy(dispatch,compute_root.begin());
    check(offscreen_indexed(compute_root));
    chain[15] = 0;
    check(!offscreen_indexed(chain));
    std::vector<uint32_t> direct{0xc0021018,1,0,0};
    direct.insert(direct.end(),draw.begin(),draw.end());
    direct.insert(direct.end(),draw.begin(),draw.end());
    direct.insert(direct.end(),{0xc004105c,1,0,1,0,0});
    check(direct_indexed_display(direct) && !offscreen_indexed(direct));
    check(!direct_indexed_display(std::span(direct).first(direct.size()-1)));
    check(!direct_indexed_display(std::span(direct).subspan(4)));
    check(!direct_indexed_display(sequence));
    direct.insert(direct.begin(),dispatch.begin(),dispatch.end());
    check(!direct_indexed_display(direct));
    auto store = [](const char* path) {
        Checkpoints options;
        const char* args[]{"runner","game","--execute-scoped","--shader-store",path};
        return options.parse(5,args);
    };
    check(store("/tmp/local-store") && !store("relative"));
    constexpr uint32_t slot = 0x100000, base = 0x1000000, descriptor = base + 0x800;
    constexpr uint32_t cx = base+0x1000, label = base+0x2000, indices = base+0x3000;
    constexpr uint32_t image = base + 65536, size = 65536;
    auto engine = cpu::unicorn();
    engine->map(slot, 16384, 6);
    engine->protect_data(slot, 16384, 6);
    engine->write(slot, std::bit_cast<std::array<uint8_t,8>>(uint64_t(base)));
    services::ScopedMap mappings;
    services::ScopedVm vm;
    auto all = [](uint64_t,uint64_t) { return true; };
    check(!mappings.map(*engine, {.rdi=slot, .rsi=2*size, .rdx=0x32, .rcx=0x10}, all, all));
    gpu::SubmissionCapture c{};
    c.origin = gpu::Origin::live;
    c.queue_id = c.sequence = 1;
    c.submit_pc = 0x400000;
    c.commands.address = base;
    const std::array<uint32_t,16> context{
        0x318, image >> 8, 0x390, 0, 0x31b, 0, 0x31c, 0x8828, 0x31d, 0,
        0x31e, 0x48, 0x3b0, (127 << 14) | 127, 0x3b8, 0x4dc00000};
    const auto table = std::bit_cast<std::array<uint8_t,sizeof(context)>>(context);
    c.resources = {{cx, {table.begin(), table.end()}}, {label, std::vector<uint8_t>(8)},
                   {indices, std::vector<uint8_t>(12)}, {image, std::vector<uint8_t>(size, 0xf1)}};
    auto& w = c.commands.words;
    w = {0xc0039f00, cx, 0, 0x80000000, 8, 0xc0017600, 0x8c, 7,
         0xc0002f00, 1, 0xc0012600, indices, 0, 0xc0001300, 6, 0xc0017a00, 0x20000243,
         0x400, 0xc0033500, 6, 0, 6, 0};
    const auto scratch = base + uint32_t(w.size()+1)*4;
    w.insert(w.end(), {
        0xc0081000, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0xc0055000, 0x40000000, 0, 0, scratch, 0, 4,
        0xc0064900, 0x514, 0x20000000, scratch, 0, 1, 0, 0,
        0xc0027904, 0x342, 0xc8010000, scratch,
        0xc0053c00, 0x13, scratch, 0, 1, UINT32_MAX, 0x19,
        0xc0017904, 0x342, 0xc8000000,
        0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x103c0,
        0xc0017600, 0xc, 23, 0xc0064900, 0x528, 0x60000000, label, 0, 0, 0, 0});
    engine->write(base, {reinterpret_cast<const uint8_t*>(w.data()), w.size()*4});
    std::vector<gpu::Snapshot> memory;
    for (const auto& r : c.resources) {
        memory.push_back({r.address, r.bytes});
        engine->write(r.address,r.bytes);
    }
    const auto queue = gpu::CommandReducer{}.reduce_indexed({w, memory}, base);
    std::array writes{gpu::Resource{image, std::vector<uint8_t>(size, 0x78)}};
    ScopedQueueRegisters regs;
    std::set<gpu::Address> programs;
    auto commit = [&](const auto& source, const auto& steps) {
        return commit_scoped_offscreen(*engine, mappings, vm, regs, source, steps, writes, programs, descriptor,
                                       [] { return uint64_t{0x1122334455667788}; });
    };
    auto snapshot = [&] {
        std::vector<uint8_t> result(2*size);
        engine->read(base,result);
        return result;
    };
    auto expected = snapshot();
    auto reject = [&](const auto& source, const auto& steps, std::string_view reason) {
        const auto before = snapshot();
        try { commit(source, steps); }
        catch (const std::runtime_error& e) {
            check(e.what() == reason && before == snapshot() &&
                  !regs.vertex_present[0] && !regs.pixel_present[0]);
            return;
        }
        throw std::runtime_error("offscreen_commit_accepted");
    };
    constexpr auto invalid = "invalid_scoped_offscreen_submission";
    programs.insert(image);
    reject(c,queue,invalid);
    programs = {label};
    reject(c,queue,invalid);
    programs.clear();
    auto bad = queue;
    std::get<gpu::IndexedDrawStep>(bad.steps.front()).indices.instances = 2;
    reject(c,bad,invalid);
    bad = queue;
    std::get<gpu::SyncStep>(bad.steps.back()).address = indices;
    reject(c,bad,invalid);
    bad = queue;
    std::get<gpu::IndexedDrawStep>(bad.steps.front()).registers.reset();
    reject(c,bad,invalid);
    auto larger = c;
    larger.resources[1].bytes.resize(16);
    reject(larger,queue,invalid);
    writes.front().address = indices;
    reject(c,queue,invalid);
    writes.front().address = image;
    for (auto address : {label, indices, image+size-1}) {
        engine->write(address, std::array<uint8_t,1>{0x99});
        reject(c,queue,"stale_scoped_offscreen_snapshot");
        engine->write(address, std::span(expected).subspan(address-base,1));
    }
    const auto result = commit(c,queue);
    check(result.acquires == 1 && result.releases == 2 && result.waits == 1 && result.dma == 1 &&
          !result.interrupt && !result.blank_flip);
    check(regs.vertex_present[0] && regs.vertex[0] == 7 && regs.pixel_present[0] && regs.pixel[0] == 23);
    std::ranges::copy(writes.front().bytes, expected.begin()+size);
    expected[scratch-base] = 1;
    const auto timestamp = std::bit_cast<std::array<uint8_t,8>>(uint64_t{0x1122334455667788});
    std::ranges::copy(timestamp, expected.begin()+(label-base));
    check(snapshot() == expected && !engine->began_execution());

    // A pair of adjacent RG16 draws publishes one surface, after checking
    // both draws against a fresh reduction. No extra fence is required.
    auto batch = c;
    auto& commands = batch.commands.words;
    commands.resize((scratch-base)/4-1);
    commands.insert(commands.end(), w.begin()+8, w.begin()+commands.size());
    auto rg = context;
    rg[7] = 0x40714;
    std::memcpy(batch.resources[0].bytes.data(),rg.data(),sizeof(rg));
    batch.resources.erase(batch.resources.begin()+1); // This batch has no release label.
    batch.resources.back().bytes = writes.front().bytes;
    // Sidecar inputs stay protected even beyond the serialized file limit.
    for (size_t i=0; i<gpu::max_submission_resources; ++i)
        batch.resources.push_back({base+0x4000+i*4,std::vector<uint8_t>(4)});
    engine->write(base,{reinterpret_cast<const uint8_t*>(commands.data()),commands.size()*4});
    engine->write(cx,batch.resources.front().bytes);
    memory.clear();
    for (const auto& r : batch.resources) memory.push_back({r.address,r.bytes});
    auto draws = gpu::CommandReducer{}.reduce_indexed({commands,memory},base);
    check(draws.steps.size() == 2);
    writes.front().bytes.front() = 0x39;
    auto forged = draws;
    std::get<gpu::IndexedDrawStep>(forged.steps.back()).indices.count = 3;
    regs = {};
    reject(batch,forged,invalid);
    engine->write(batch.resources.back().address,std::array<uint8_t,1>{1});
    reject(batch,draws,"stale_scoped_offscreen_snapshot");
    engine->write(batch.resources.back().address,std::array<uint8_t,1>{0});
    const auto grouped = commit(batch,draws);
    check(!grouped.acquires && !grouped.releases && snapshot()[size] == 0x39);

    // The flip can select a previously materialized, immutable surface.
    constexpr uint32_t screen = base + 2*size;
    engine->write(slot,std::bit_cast<std::array<uint8_t,8>>(uint64_t(screen)));
    check(!mappings.map(*engine,{.rdi=slot,.rsi=size,.rdx=0x32,.rcx=0x10,.r8=2*size},all,all));
    const gpu::OfflineDisplay display{1,9,7,{screen,screen+size},0,0,0};
    batch.resources[2].bytes = writes.front().bytes;
    writes.front().bytes.front() = 0x57;
    batch.resources.push_back({label,{timestamp.begin(),timestamp.end()}});
    batch.resources.push_back({screen,std::vector<uint8_t>(size)});
    auto& surface = batch.resources.back();
    std::vector<uint8_t> linear(9*7*4);
    surface.bytes.back() = 255;
    surface.bytes[3] = 128;
    check(!gpu::read_indexed_display(surface,9,7,linear) && linear[3] == 128);
    surface.bytes[gpu::guest_surface_offset(gpu::rgba_tiles(screen,9,7),8,6)] = 52;
    check(gpu::read_indexed_display(surface,9,7,linear) && linear[linear.size()-4] == 52);
    commands.insert(commands.end(),{0xc0021018,1,0,0,0xc004105c,1,0,1,13,0,
        0xc0064900,0x528,0x42000000,label,0,9,0,0});
    engine->write(base,{reinterpret_cast<const uint8_t*>(commands.data()),commands.size()*4});
    memory.clear();
    for (const auto& r : batch.resources) memory.push_back({r.address,r.bytes});
    auto plan = gpu::plan_indexed_segments({commands,memory},base);
    check(plan.existing_display && plan.flip->argument == 13);
    auto scanout = [&] {
        return commit_scoped_offscreen(*engine,mappings,vm,regs,batch,plan.segments[0].queue,
            writes,programs,descriptor,[]{return uint64_t{0};},nullptr,{},&display);
    };
    const auto before = snapshot();
    try { (void)scanout(); check(false); }
    catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "stale_scoped_offscreen_snapshot" && snapshot() == before);
    }
    engine->write(screen,surface.bytes);
    auto retired = scanout();
    check(retired.interrupt && retired.releases == 1 && snapshot()[size] == 0x57);
    auto readback = surface.bytes;
    engine->read(screen,readback);
    check(readback == surface.bytes);

    // Two disjoint, exact shared-memory moves retire with the draw and
    // release. The existing scanout stays immutable throughout the batch.
    constexpr uint32_t src = screen + 2*size, dst = src + 2*size;
    engine->write(slot,std::bit_cast<std::array<uint8_t,8>>(uint64_t(src)));
    check(!mappings.map(*engine,{.rdi=slot,.rsi=4*size,.rdx=0x32,.rcx=0x10,.r8=3*size},all,all));
    auto moved = batch;
    moved.resources[2].bytes = writes.front().bytes;
    writes.front().bytes.front() = 0x84;
    auto& prior_label = moved.resources[moved.resources.size()-2];
    check(prior_label.address == label);
    engine->read(label,prior_label.bytes);
    for (uint32_t i=0; i<4; ++i) {
        std::vector<uint8_t> data(size,uint8_t(0x31+i));
        data.back() = uint8_t(0xca+i);
        engine->write(src+i*size,data);
        moved.resources.push_back({src+i*size,std::move(data)});
    }
    auto& words = moved.commands.words;
    const auto tail = words.size()-18;
    check(words[tail] == 0xc0021018);
    words[words.size()-3] = 10; // next interrupt release
    words.insert(words.begin()+tail,{
        0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0,
        0xc0055000,0x80000000,src,0,dst,0,0x40000000|size,
        0xc0055000,0x80000000,src+size,0,dst+size,0,0x40000000|size});
    memory.clear();
    for (const auto& r : moved.resources) memory.push_back({r.address,r.bytes});
    auto upload = [&] {
        engine->write(base,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
        return gpu::plan_indexed_segments({words,memory},base,gpu::IndexedTailPolicy::uma);
    };
    auto publish = [&](const auto& checked) {
        check(checked.existing_display && checked.segments.size()==1 && checked.copies.size()==2);
        return commit_scoped_offscreen(*engine,mappings,vm,regs,moved,checked.segments.front().queue,
            writes,programs,descriptor,[]{return uint64_t{0};},nullptr,{},&display);
    };
    auto planes = [&] {
        std::vector<uint8_t> data(4*size);
        engine->read(src,data);
        return data;
    };
    auto unchanged = [&](const auto& checked, std::string_view reason) {
        const auto old = snapshot(), old_planes = planes();
        try { (void)publish(checked); check(false); }
        catch (const std::runtime_error& e) {
            check(reason == e.what() && snapshot() == old && planes() == old_planes);
        }
    };
    words[tail+8+7+4] = image;
    unchanged(upload(),invalid);
    words[tail+8+7+4] = dst+size;
    const auto checked = upload();
    check(checked.copies[1].source==src+size && checked.copies[1].destination==dst+size &&
          checked.copies[1].bytes==size);
    auto copied = planes();
    engine->write(src+2*size-1,std::array<uint8_t,1>{0});
    unchanged(checked,"stale_scoped_offscreen_snapshot");
    engine->write(src+2*size-1,std::span(copied).subspan(2*size-1,1));
    const auto applied = publish(checked);
    std::copy_n(copied.begin(),2*size,copied.begin()+2*size);
    check(applied.interrupt && applied.acquires==1 && applied.releases==1 && planes()==copied);
    const auto final = snapshot();
    check(final[size]==0x84 && final[label-base]==10);
    engine->read(screen,readback);
    check(readback == surface.bytes);

    // Each copy fits the ordinary submission cap, but their combined
    // destinations exceed it. The shared-memory tail retires atomically.
    {
        constexpr uint32_t extent = 33*size, source = src+4*size, destination = source+2*extent;
        static_assert(extent < gpu::max_submission_bytes && 2*extent > gpu::max_submission_bytes);
        engine->write(slot,std::bit_cast<std::array<uint8_t,8>>(uint64_t(source)));
        check(!mappings.map(*engine,{.rdi=slot,.rsi=4*extent,.rdx=0x32,.rcx=0x10,.r8=7*size},all,all));
        moved.resources.resize(batch.resources.size());
        moved.resources[2].bytes = writes.front().bytes;
        writes.front().bytes.front() = 0x91;
        engine->read(label,moved.resources[moved.resources.size()-2].bytes);
        words[words.size()-3] = 11;
        for (uint32_t i=0; i<2; ++i) {
            const auto at = tail+8+i*7;
            words[at+2] = source+i*extent;
            words[at+4] = destination+i*extent;
            words[at+6] = 0x40000000 | extent;
            std::vector<uint8_t> data(extent);
            for (size_t j=0; j<data.size(); ++j) data[j] = uint8_t(j+j/size+73*i);
            engine->write(words[at+2],data);
            moved.resources.push_back({words[at+2],std::move(data)});
            moved.resources.push_back({words[at+4],std::vector<uint8_t>(extent)});
        }
        memory.clear();
        for (const auto& r : moved.resources) memory.push_back({r.address,r.bytes});
        const auto large = upload();
        const auto done = publish(large);
        check(done.interrupt && done.releases == 1 && done.acquires == 1);
        const auto committed = snapshot();
        check(committed[size] == 0x91 && committed[label-base] == 11);
        std::vector<uint8_t> plane(extent);
        for (uint32_t i=0; i<2; ++i) {
            const auto& original = moved.resources[batch.resources.size()+2*i].bytes;
            for (auto address : {source,destination}) {
                engine->read(address+i*extent,plane);
                check(plane == original);
            }
        }
        engine->read(screen,readback);
        check(readback == surface.bytes);
    }

    constexpr uint32_t child = base+0x8000, target = base+0x9000, child_cx = cx+0x100;
    // A second draw inherits the first attachment across the jump. Only
    // the final child carries the shared-memory copy and scanout request.
    {
        auto source = batch;
        auto& root = source.commands.words;
        source.resources[2].bytes = writes.front().bytes;
        engine->read(label,source.resources[source.resources.size()-2].bytes);
        writes.front().bytes.front() = 0x96;
        for (auto address : {src+size,dst}) {
            gpu::Resource r{address,std::vector<uint8_t>(size)};
            engine->read(address,r.bytes);
            source.resources.push_back(std::move(r));
        }
        std::vector<uint32_t> body(root.begin()+23,root.begin()+tail);
        body.insert(body.end(),{0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0});
        const auto local = body.size();
        body.insert(body.end(),{0xc0055000,0x80000000,src+size,0,dst,0,0x40000000|size});
        body.insert(body.end(),root.begin()+tail,root.end());
        body[body.size()-3] = 12;
        root.resize(23);
        root.insert(root.end(),{0xc00c3f00,1,0,0,0,0,0,0,child,0,uint32_t(body.size()),0,0,0});
        const auto consumed = root.size();
        root.push_back(0xffffffff); // unreachable, excluded from logical offsets
        source.resources.push_back({child,std::vector<uint8_t>(body.size()*4)});
        auto install = [&](uint32_t endpoint) {
            body[local+4] = endpoint;
            auto& bytes = source.resources.back().bytes;
            std::memcpy(bytes.data(),body.data(),bytes.size());
            engine->write(child,bytes);
        };
        install(dst);
        engine->write(base,{reinterpret_cast<const uint8_t*>(root.data()),root.size()*4});
        ScopedRegisterHistory history(true,true);
        services::ScopedShader shaders;
        history.submit(*engine,mappings,shaders,source);
        std::vector<gpu::Snapshot> inputs;
        for (const auto& r : source.resources) inputs.push_back({r.address,r.bytes});
        const auto submitted = gpu::plan_indexed_segments({root,inputs},base,gpu::IndexedTailPolicy::uma);
        check(submitted.existing_display && submitted.segments.size()==2 && submitted.draws==2 &&
              submitted.copies.size()==1 && submitted.copies.front().offset==consumed+local &&
              submitted.wait->offset==consumed+local+7);
        ScopedQueueRegisters state;
        auto retire = [&](const gpu::IndexedSegments& proposal) {
            return commit_scoped_offscreen(*engine,mappings,vm,state,source,proposal.segments.front().queue,
                writes,programs,descriptor,[]{return uint64_t{0};},&history,{},&display,&proposal);
        };
        auto refused = [&](const auto& proposal, std::string_view reason) {
            const auto prior = snapshot(), prior_planes = planes();
            try { (void)retire(proposal); check(false); }
            catch (const gpu::Error& e) { check(reason==e.reason && e.offset==consumed+local); }
            catch (const std::runtime_error& e) { check(reason==e.what()); }
            engine->read(screen,readback);
            check(snapshot()==prior && planes()==prior_planes && readback==surface.bytes &&
                  !state.vertex_present[0] && !state.pixel_present[0]);
        };
        auto forged = submitted;
        forged.copies.front().offset = local;
        refused(forged,invalid);
        forged = submitted;
        forged.copies.front().destination += size;
        refused(forged,invalid);
        install(child);
        refused(submitted,"indexed_copy_alias");
        install(dst);
        auto prior = snapshot(), expected_planes = planes();
        check(expected_planes[size] != expected_planes[2*size]);
        std::copy_n(expected_planes.begin()+size,size,expected_planes.begin()+2*size);
        const auto done = retire(submitted);
        check(done.interrupt && done.acquires==1 && done.releases==1 && state.vertex_present[0] &&
              state.vertex[0]==7 && planes()==expected_planes);
        prior[label-base] = 12;
        std::ranges::copy(writes.front().bytes,prior.begin()+size);
        engine->read(screen,readback);
        check(snapshot()==prior && readback==surface.bytes);
    }

    // Two different offscreen targets. The child inherits the root's format,
    // changes only the address and dimensions, then publishes a timestamp.
    auto chained = [&](bool acquire, bool alias, bool stale) {
        auto source = c;
        std::memcpy(source.resources[0].bytes.data(),rg.data(),sizeof(rg));
        const auto destination = alias ? child : target;
        auto add_words = [&](uint32_t address, const auto& data) {
            const auto* bytes = reinterpret_cast<const uint8_t*>(data.data());
            source.resources.push_back({address,{bytes,bytes+data.size()*4}});
        };
        add_words(child_cx,std::array<uint32_t,4>{0x318,destination>>8,0x3b0,63u<<14});
        std::vector<uint32_t> body{0xc0039f00,child_cx,0,0x80000000,2,
                                   0xc0227600,0xc,37};
        body.resize(5+36); // Complete SET_SH_REG, making the child exactly one 256-byte row.
        body.insert(body.end(),w.begin()+8,w.begin()+23);
        body.insert(body.end(),{0xc0064900,0x528,0x60000000,label,0,0,0,0});
        check(body.size()==64);
        add_words(child,body);
        if (!alias) source.resources.push_back({target,std::vector<uint8_t>(256,0x51)});
        auto& root = source.commands.words;
        root.resize(23);
        if (acquire) root.insert(root.end(),w.begin()+23,w.end()-11); // scratch and acquire
        root.insert(root.end(),{0xc00c3f00,1,0,0,0,0,0,0,child,0,uint32_t(body.size()),0,0,0,0xffffffff}); // unreachable suffix
        engine->write(base,{reinterpret_cast<const uint8_t*>(root.data()),root.size()*4});
        std::vector<gpu::Snapshot> inputs;
        for (const auto& r : source.resources) {
            engine->write(r.address,r.bytes);
            inputs.push_back({r.address,r.bytes});
        }
        const auto submitted = gpu::plan_indexed_segments({root,inputs},base,gpu::IndexedTailPolicy::uma);
        check(submitted.segments.size()==2 && submitted.segments.back().address==child && submitted.draws==2);
        const std::array outputs{gpu::Resource{image,std::vector<uint8_t>(size,0x63)},
                                 gpu::Resource{destination,std::vector<uint8_t>(256,0x96)}};
        ScopedQueueRegisters state;
        if (stale) engine->write(child+7*4,std::array<uint8_t,1>{38});
        auto prior = snapshot();
        auto retire = [&] {
            return commit_scoped_offscreen(*engine,mappings,vm,state,source,submitted.segments.front().queue,
                outputs,programs,descriptor,[]{return uint64_t{0x1122334455667788};},
                nullptr,{},nullptr,&submitted);
        };
        if (!acquire || alias || stale) {
            try { (void)retire(); }
            catch (const std::runtime_error& e) {
                check(std::string_view(e.what()) == (stale ? "stale_scoped_offscreen_snapshot" : invalid));
                check(snapshot()==prior && !state.vertex_present[0] && !state.pixel_present[0]);
                return;
            }
            throw std::runtime_error("accepted invalid offscreen child");
        }
        const auto result = retire();
        check(result.acquires==1 && result.releases==2 && !result.interrupt && !result.blank_flip);
        prior[scratch-base] = 1;
        check(state.vertex_present[0] && state.vertex[0]==7 && state.pixel_present[0] && state.pixel[0]==37);
        for (const auto& r : outputs) std::ranges::copy(r.bytes,prior.begin()+(r.address-base));
        std::ranges::copy(timestamp,prior.begin()+(label-base));
        check(snapshot()==prior);
    };
    chained(true,false,true);
    chained(true,true,false);
    chained(false,false,false);
    chained(true,false,false);
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
