#include "scoped_offscreen.hpp"
#include "scoped_live.hpp"
#include <fstream>

using namespace ps5;
using namespace ps5::runtime::live_profile;
namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_offscreen_commit_mismatch");
}

static_assert([] {
    constexpr size_t mib = 1u << 20;
    ScopedComputeBudget budget;
    if (!budget.charge(128*mib) || !budget.charge(128*mib) || budget.charge(1)) return false;
    if (budget.charge(128*mib+1,true) || !budget.charge(128*mib,true) || budget.charge(1,true))
        return false;
    auto display = ScopedComputeBudget::postprocess();
    if (display.charge(128*mib+1)) return false;
    for (int i=0;i<5;++i)
        if (!display.charge(128*mib,i%2)) return false;
    if (display.charge(1,true) || display.charge(1) || display.used!=640*mib) return false;
    ScopedComputeBudget reversed;
    return reversed.charge(96*mib,true) && reversed.charge(64*mib,true) &&
           reversed.charge(128*mib) && reversed.charge(96*mib) && !reversed.charge(1) &&
           reversed.used == 384*mib;
}());

void compute_to_post_depth() {
    using Output = ScopedOffscreenOutput;
    using Plane = ScopedGeometryPlane;
    for (const bool stencil : {true,false}) {
        const Output::Descriptor d = stencil
            ? Output::Descriptor{0x21000,0xc0500000,0x21bc3bf,0xd1800204,0,0x700000,0,0}
            : Output::Descriptor{0x22000,0xc0700000,0x21803b,0xd1800204,0,0x700000,0,0};
        const auto plane = stencil ? Plane::stencil : Plane::depth;
        const auto address = gpu::Address(d[0])<<8;
        const size_t bytes = (stencil ? 135 : 2) * 65536;
        gpu::IndexedDepthLayout db{};
        db.width = stencil ? 3840 : 240;
        db.height = stencil ? 2160 : 135;
        db.element = stencil ? 4 : 2;
        (stencil ? db.stencil : db.depth) = {address,bytes};
        (stencil ? db.write_stencil : db.write_depth) = true;
        Output seed{bytes,false,Plane::none,&d};
        check(!seed.merge(address,bytes,false,plane,nullptr));
        check(!seed.merge(address,bytes-1,false,plane,&db));
        check(!seed.merge(address+65536,bytes,false,plane,&db));
        check(!seed.merge(address,bytes,false,Plane::color,&db));
        auto bad = db;
        --bad.width; // Identical padded size is insufficient.
        check(!seed.merge(address,bytes,false,plane,&bad));
        bad = db;
        bad.write_stencil = bad.write_depth = false;
        check(!seed.merge(address,bytes,false,plane,&bad));
        auto prior = seed;
        check(prior.merge(address,bytes,false,Plane::none,nullptr));
        check(!prior.merge(address,bytes,false,plane,&db));
        check(seed.merge(address,bytes,false,plane,&db));
        check(seed.geometry == plane && !seed.direct_image && !seed.compute_buffer_only);
        check(seed.merge(address,bytes,false,plane,&db));
        check(!seed.merge(address,bytes,false,Plane::none,nullptr));
    }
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
    check(requests.take_pause() == 5s && requests.take_pause() == 0s);
}
}

int main() try {
    compute_to_post_depth();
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
    // Reuse the mapped planes for a final two-target 2D pass. Each
    // metadata page includes padding which must survive publication.
    {
        constexpr uint32_t keys = base+0x9000;
        gpu::SubmissionCapture pass{gpu::Origin::live,1,1,0x400000,{base,{}},{},{},{}};
        auto& words = pass.commands.words;
        services::ScopedShader shaders;
        auto owned = [&](uint64_t a,size_t n,bool) { return mappings.owns_virtual(a,n); };
        auto save = [&](uint32_t a,size_t n) {
            auto& r = pass.resources.emplace_back(gpu::Resource{a,std::vector<uint8_t>(n)});
            engine->read(a,r.bytes);
        };
        auto stage = [&](uint32_t type,uint32_t reg) {
            const auto h = base+0x4000+256*type, code = base+0x5000+256*type;
            std::array<uint32_t,28> header{};
            header[0]=0x34333231; header[1]=0x18; header[8]=96-32;
            header[16]=sizeof(header); header[17]=16;
            header[22]=type<<16; header[23]=2; header[24]=reg; header[26]=reg+1;
            engine->write(h,std::bit_cast<std::array<uint8_t,sizeof(header)>>(header));
            engine->write(code,std::array<uint8_t,4>{0,0,0x81,0xbf});
            check(!shaders.create(engine->memory(),slot+32*type,h,code,owned));
            save(h,sizeof(header));
            save(code,16);
            words.insert(words.end(),{0xc0027600,reg,code>>8,0});
        };
        stage(2,0xc8);
        stage(1,8);
        std::map<uint32_t,uint32_t> context{
            {0xc,0},{0xd,0x400040},{0x8e,0xff},{0x8f,0xff},{0x94,0},{0x95,0x400040},
            {0xb4,0},{0xb5,0x3f800000},{0x10f,0x42000000},{0x110,0x42000000},
            {0x111,0xc2000000},{0x112,0x42000000},{0x113,0x3f800000},{0x114,0},
            {0x1c5,0x49},{0x1e0,0x20010001},{0x1e1,0x20010001},{0x200,0},{0x203,0x10},
            {0x204,0x1080000},{0x205,0x240},{0x207,0},{0x292,2},{0x2d5,0x02002000},{0x2f8,0}};
        std::vector<gpu::Resource> outputs;
        for (uint32_t i : {0u,1u}) {
            const auto plane = i ? src : image, page = keys+i*4096, stride = 15*i;
            context[0x318+stride] = plane>>8;
            context[0x31b+stride] = context[0x31d+stride] = 0;
            context[0x31c+stride] = i ? 0x10040730 : 0x10040738;
            context[0x31e + stride] = 0x180028;
            context[0x323+stride] = context[0x324+stride] = 0;
            context[0x325+stride] = page>>8;
            context[0x390+i] = context[0x3a8+i] = 0;
            context[0x3b0+i] = (63<<14)|63;
            context[0x3b8+i] = 0x4dc6c000;
            engine->write(page,std::vector<uint8_t>(4096,0x55));
            save(plane,size);
            save(page,4096);
            outputs.push_back({plane,std::vector<uint8_t>(size,uint8_t(i+3))});
            outputs.push_back(pass.resources.back());
            std::fill_n(outputs.back().bytes.begin(),256,0xff);
        }
        save(indices,12);
        constexpr uint32_t uc = cx + 0x400;
        engine->write(uc,std::bit_cast<std::array<uint8_t,8>>(std::array<uint32_t,2>{0x242,4}));
        save(uc,8);
        words.insert(words.end(),{0xc0039f00,cx,0,0x80000000,uint32_t(context.size()),
                                  0xc0036400,uc,0,0x80000000,1});
        words.insert(words.end(),w.begin()+8,w.begin()+23);
        engine->write(base,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
        pass.resources.push_back({cx,{}});
        ScopedQueueRegisters state;
        auto publish = [&] {
            auto& bytes = pass.resources.back().bytes;
            bytes.clear();
            for (auto [reg,value] : context) {
                const auto pair = std::bit_cast<std::array<uint8_t,8>>(std::array{reg,value});
                bytes.insert(bytes.end(),pair.begin(),pair.end());
            }
            engine->write(cx,bytes);
            std::vector<gpu::Snapshot> snapshots;
            for (const auto& r : pass.resources) snapshots.push_back({r.address,r.bytes});
            const auto steps = gpu::CommandReducer{}.reduce_indexed({words,snapshots},base);
            const auto verified = verify_scoped_offscreen_programs(*engine,shaders,pass,steps,owned);
            return commit_scoped_offscreen(*engine,mappings,vm,state,pass,steps,outputs,verified,
                descriptor,[]{return uint64_t{};});
        };
        auto unchanged = [&] {
            for (const auto& r : pass.resources) {
                auto bytes = r.bytes;
                engine->read(r.address,bytes);
                check(bytes == r.bytes);
            }
        };
        context[0x2d5] = 0;
        try { (void)publish(); check(false); }
        catch (const gpu::Error& e) { check(std::string_view(e.reason) == "unsupported_vertex_routing"); }
        unchanged();
        context[0x2d5] = 0x02002000;
        outputs.back().bytes[256] ^= 1;
        try { (void)publish(); check(false); }
        catch (const std::runtime_error& e) { check(std::string_view(e.what()) == "changed_scoped_key_padding"); }
        unchanged();
        outputs.back().bytes[256] ^= 1;
        const auto result = publish();
        check(!result.blank_flip && !result.interrupt);
        for (const auto& r : outputs) {
            std::vector<uint8_t> bytes(r.bytes.size());
            engine->read(r.address,bytes);
            check(bytes == r.bytes);
        }

        // A compute write, acquire and specialized read follow the draw.
        // The physical payload is separate from both the SH user table and
        // all graphics planes. Authentication still uses real registration.
        constexpr uint32_t h = base+0x4000, code = base+0x5000;
        constexpr uint32_t payload = base+0x6000, eud = base+0x7000;
        std::array<uint32_t,48> header{};
        header[0]=0x34333231; header[1]=0x18; header[2]=112-8; header[8]=96-32;
        header[16]=sizeof(header); header[17]=16; header[23]=2;
        header[24]=0x20c; header[26]=0x20d;
        header[28]=168-112; header[32]=190-128;
        header[38]=4; header[39]=11; header[40]=1; // four EUD words, one RW V#
        header[44]=4u<<16; header[47]=0x8000u<<16; // EUD at s4, V# at s0
        engine->write(h,std::bit_cast<std::array<uint8_t,sizeof(header)>>(header));
        engine->write(code,std::array<uint8_t,4>{0,0,0x81,0xbf});
        check(!shaders.create(engine->memory(),slot+96,h,code,owned));
        for (auto& r : pass.resources) engine->read(r.address,r.bytes);
        save(h,sizeof(header));
        save(code,16);
        save(eud,16);
        engine->write(payload,std::vector<uint8_t>(128,0x33));
        save(payload,128);
        outputs.push_back(pass.resources.back());
        const auto draw_words = words.size();
        auto commit_grids = [&](std::span<const gpu::IndexedGridProof> proofs) {
            engine->write(base,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
            std::vector<gpu::Snapshot> snapshots;
            for (const auto& r : pass.resources) snapshots.push_back({r.address,r.bytes});
            const auto steps = gpu::CommandReducer{}.reduce_indexed({words,snapshots},base);
            const auto verified = verify_scoped_offscreen_programs(*engine,shaders,pass,steps,owned);
            return commit_scoped_offscreen(*engine,mappings,vm,state,pass,steps,outputs,verified,
                descriptor,[]{return uint64_t{};},nullptr,proofs);
        };
        auto grids = [&](uint32_t read_base, uint32_t records, uint32_t table) {
            words.resize(draw_words);
            std::vector<gpu::IndexedGridProof> proofs;
            auto grid = [&](uint32_t address,uint32_t count,uint32_t ptr,bool write) {
                const std::array<uint32_t,4> sharp{address,16u<<16,count,0x5204};
                words.insert(words.end(),{0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0,
                     0xc0027600,0x20c,code>>8,0,0xc0017600,0x213,6u<<1,0xc0067600,0x240});
                words.insert(words.end(),sharp.begin(),sharp.end());
                words.insert(words.end(),{ptr,0});
                proofs.push_back({words.size(),{{sharp,!write,write,!write}},{}});
                words.insert(words.end(),{0xc0031500,1,1,1,0x41});
            };
            grid(payload,8,eud,true);
            grid(read_base,records,table,false);
            return commit_grids(proofs);
        };
        auto reject_grid = [&](uint32_t address,uint32_t count,uint32_t table = eud) {
            try { (void)grids(address,count,table); }
            catch (const std::runtime_error& e) {
                check(std::string_view(e.what()) == invalid);
                unchanged();
                return;
            }
            throw std::runtime_error("accepted aliased specialized input");
        };
        outputs[2].bytes.front() ^= 1; // Earlier independent write must not leak on rejection.
        outputs.back().bytes.back() ^= 1;
        reject_grid(payload,8);
        outputs.back().bytes.back() ^= 1;
        reject_grid(payload,7); // prefix
        reject_grid(payload+16,7); // interior
        reject_grid(payload,8,payload); // EUD alias
        reject_grid(image,size/16); // equal bytes but a draw output
        outputs[2].bytes.front() ^= 1;
        check(grids(payload,8,eud).acquires == 2);
        unchanged();

        // Register the same V# and EUD with an additional direct RW T# at s8.
        // This Standard4KB image cannot be journaled as a 64 KiB tiled plane.
        constexpr uint32_t h4 = h+0x300, code4 = code+0x300, target4 = dst+4096;
        std::array<uint32_t,52> mixed_header{};
        std::ranges::copy(header,mixed_header.begin());
        mixed_header[16] = sizeof(mixed_header);
        mixed_header[40] = 2;
        mixed_header[48] = 8;
        engine->write(h4,std::bit_cast<std::array<uint8_t,sizeof(mixed_header)>>(mixed_header));
        engine->write(code4,std::array<uint8_t,4>{0,0,0x81,0xbf});
        check(!shaders.create(engine->memory(),slot+128,h4,code4,owned));
        save(h4,sizeof(mixed_header));
        save(code4,16);
        save(target4,4*5*4096);
        constexpr std::array<uint32_t,8> texture{target4>>8,(71u<<20)|(3u<<30),(67u<<14)|29u,
                                               0x90500fac,0,0x700000,0,0};
        constexpr std::array<uint32_t,4> buffer{payload,16u<<16,8,0x5204};
        words.resize(draw_words);
        words.insert(words.end(),{0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0,
                     0xc0027600,0x20c,code4>>8,0,0xc0017600,0x213,16u<<1,0xc0107600,0x240});
        words.insert(words.end(),buffer.begin(),buffer.end());
        words.insert(words.end(),{eud,0,0,0});
        words.insert(words.end(),texture.begin(),texture.end());
        const std::array proofs{gpu::IndexedGridProof{words.size(),{{buffer,false,true}},{},{{38,texture,true}}}};
        words.insert(words.end(),{0xc0031500,1,1,1,0x41});
        outputs.push_back(pass.resources.back());
        outputs.back().bytes[0] ^= 1;
        outputs.back().bytes[19*4096] ^= 1; // First active texel in the partial bottom-right tile.
        check(commit_grids(proofs).acquires == 1);
        auto committed = pass.resources.back().bytes;
        engine->read(target4,committed);
        check(committed == outputs.back().bytes);

        // Reuse the registered programs for a 3-slot BGRA8 pass with
        // writable D32, S8 and HTILE. All nine outputs must retire together.
        words.resize(draw_words);
        pass.resources.resize(4); // just the two program allocations
        save(indices,12);
        save(uc,8);
        outputs.clear();
        context[0x8e] = context[0x8f] = 0xfff;
        context[0x1c5] = 0x444;
        auto plane = [&](uint32_t address, size_t bytes, uint8_t value) {
            save(address,bytes);
            outputs.push_back({address,std::vector<uint8_t>(bytes,value)});
        };
        for (uint32_t i=0; i<3; ++i) {
            const auto address = src+i*size, page = keys+i*4096, stride = i*15;
            context[0x1e0+i] = 0;
            context[0x318+stride] = address>>8;
            context[0x31b+stride] = context[0x31d+stride] = 0;
            context[0x31c+stride] = 0x10008828;
            context[0x31e + stride] = 0x180028;
            context[0x323+stride] = context[0x324+stride] = 0;
            context[0x325+stride] = page>>8;
            context[0x390+i] = context[0x3a8+i] = 0;
            context[0x3b0+i] = (63<<14)|63;
            context[0x3b8+i] = 0x4dc6c000;
            engine->write(page,std::vector<uint8_t>(4096,0x40));
            plane(address,size,0x90+i);
            plane(page,4096,0xff);
        }
        constexpr auto z = src+3*size, stencil = z+size, ht = stencil+size;
        context[0] = context[2] = context[0xa] = context[0xb] = 0;
        context[5] = ht>>8;
        context[7] = (63<<16)|63;
        context[0x10] = (1u<<29)|(24u<<4)|3;
        context[0x11] = (24u<<4)|1;
        context[0x12] = context[0x14] = z>>8;
        context[0x13] = context[0x15] = stencil>>8;
        for (uint32_t r=0x1a; r<=0x1e; ++r) context[r] = 0;
        context[0x200] = 7;
        context[0x10b] = 0x30; context[0x10c] = 0xff0000;
        plane(z,size,0x51);
        plane(stencil,size,0x15);
        std::vector<uint8_t> metadata(32768);
        auto fill = [&](auto& bytes,uint32_t value) {
            for (size_t i=0; i<bytes.size(); i+=4) std::memcpy(bytes.data()+i,&value,4);
        };
        fill(metadata,0xfffff30f);
        engine->write(ht,metadata);
        plane(ht,metadata.size(),0);
        fill(outputs.back().bytes,0xfffff3ff);
        // A read-only interval straddles two adjacent direct mappings.
        constexpr auto split = screen-32;
        check(mappings.covers_virtual(split,64) && !mappings.owns_virtual(split,64));
        const auto split_index = pass.resources.size();
        save(split,64);
        pass.resources.push_back({cx,{}});
        words[12] = uint32_t(context.size());
        engine->write(base,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
        auto reject_geometry = [&](std::string_view why) {
            try { (void)publish(); check(false); }
            catch (const gpu::Error& e) { check(why == e.reason); }
            catch (const std::runtime_error& e) { check(why == e.what()); }
            unchanged();
        };
        outputs[5].bytes.back() ^= 1;
        reject_geometry("invalid_geometry_keys");
        outputs[5].bytes.back() ^= 1;
        outputs.back().bytes.back() ^= 1;
        reject_geometry("invalid_geometry_htile");
        outputs.back().bytes.back() ^= 1;
        outputs.back().address = z;
        reject_geometry("invalid_geometry_outputs");
        outputs.back().address = ht;
        context[0x12] = context[0x14] = src>>8;
        reject_geometry("indexed_geometry_alias");
        context[0x12] = context[0x14] = z>>8;
        context[0x200] = 2; // Read-only DB does not authorize the three extra outputs.
        reject_geometry(invalid);
        context[0x200] = 7;
        // A late permission failure cannot leak any earlier CB or DB writes.
        engine->protect_data(ht,metadata.size(),4);
        reject_geometry("invalid_scoped_write_target");
        engine->protect_data(ht,metadata.size(),6);
        auto stale = pass.resources[split_index].bytes;
        stale.back() ^= 1;
        engine->write(split,stale);
        try { (void)publish(); check(false); }
        catch (const std::runtime_error& e) { check(std::string_view(e.what()) == "stale_scoped_offscreen_snapshot"); }
        engine->write(split,pass.resources[split_index].bytes);
        unchanged();
        check(!publish().blank_flip);
        for (const auto& r : outputs) {
            std::vector<uint8_t> bytes(r.bytes.size());
            engine->read(r.address,bytes);
            check(bytes == r.bytes);
        }

        // Scalar fills produce the complete RGBA16 key page, a BGRA key
        // page and depth-only HTILE. The original padding is deliberately
        // different from the acquired contents. The draw can only expand
        // the first 256 bytes of slot zero, not the rest of its page.
        constexpr uint32_t fh = h+0x600, fc = code+0x600, constants = base+0x8000;
        constexpr uint32_t single = cx+0x500, query_cx = cx+0x600, counters = base+0xc000;
        const std::array<uint32_t,12> kernel{
            0xd7460000,8u|(134u<<9)|(256u<<18),0xf4200002u|(106u<<6),0xfa000000,
            0xbf8cc07f,0x7e02026a,0xe0102000,0x80000100,0xbf810000};
        std::array<uint32_t,52> fhdr{};
        std::ranges::copy(header,fhdr.begin());
        fhdr[16] = sizeof(fhdr); fhdr[17] = sizeof(kernel);
        fhdr[30] = 192-120; fhdr[32] = 194-128;
        fhdr[38] = 0; fhdr[39] = 11|(1<<16); fhdr[44] = 0xffff0000;
        fhdr[47] = 0; fhdr[48] = 0x80008004; // Read s4, write s0, no EUD.
        engine->write(fh,std::bit_cast<std::array<uint8_t,sizeof(fhdr)>>(fhdr));
        engine->write(fc,std::bit_cast<std::array<uint8_t,sizeof(kernel)>>(kernel));
        check(!shaders.create(engine->memory(),slot+160,fh,fc,owned));
        context[0x31c] = 0x10040730;
        context[0x10] = 0xa0000183;
        context[0x11] = 0x20000181;
        context[0x203] = 0;
        pass.resources.pop_back(); // Replace the original CX table.
        for (auto& r : pass.resources) engine->read(r.address,r.bytes);
        save(fh,sizeof(fhdr));
        save(fc,sizeof(kernel));
        engine->write(constants,std::vector<uint8_t>(32,0));
        engine->write(constants,std::vector<uint8_t>(4,0x40));
        save(constants,32);
        auto table_at = [&](uint32_t address, std::span<const uint32_t> data) {
            engine->write(address,{reinterpret_cast<const uint8_t*>(data.data()),data.size_bytes()});
            save(address,data.size_bytes());
        };
        std::vector<uint32_t> pairs;
        for (auto [reg,value] : context) pairs.insert(pairs.end(),{reg,value});
        table_at(cx,pairs);
        table_at(single,std::array<uint32_t,10>{0x8e,7,0x8f,7,0x1c5,4,0x200,0,0x325,keys>>8});
        table_at(query_cx,std::array<uint32_t,6>{0x8e,0,0x8f,0,0x200,0x62});
        save(counters,256);
        save(counters+256,8);
        std::fill(outputs[1].bytes.begin()+256,outputs[1].bytes.end(),0x40);
        fill(outputs.back().bytes,0xfffc000f);
        outputs.front().bytes.front() ^= 1;
        const auto mrt = words;
        words = {0xc0067600,0x204,0,0,0,64,1,1,0xc0027600,0x20c,fc>>8,0,
                 0xc0027600,0x212,0x402c0040,0x90};
        std::vector<gpu::IndexedGridProof> seeds;
        auto seed = [&](uint32_t dest, uint32_t bytes, uint32_t cb) {
            const std::array<uint32_t,4> write{dest,4u<<16,bytes/4,0x14204};
            const std::array<uint32_t,4> read{cb,16u<<16,1,0x4dfac};
            words.insert(words.end(),{0xc0087600,0x240});
            words.insert(words.end(),write.begin(),write.end());
            words.insert(words.end(),read.begin(),read.end());
            seeds.push_back({words.size(),{{read,true,false,true},{write,false,true}},{},{},base});
            words.insert(words.end(),{0xc0031500,bytes/256,1,1,0x41});
        };
        seed(keys,4096,constants);
        seed(keys+4096,4096,constants);
        seed(ht,32768,constants+16);
        auto barrier = [&] {
            words.insert(words.end(),{0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0});
        };
        barrier();
        const auto acquire_word = words.size()-8;
        words.insert(words.end(),mrt.begin(),mrt.end());
        barrier();
        // Repeated acquired MRT uses the expanded plane, not the old zero fill.
        words.insert(words.end(),mrt.begin(),mrt.end());
        barrier();
        words.insert(words.end(),{0xc0039f00,single,0,0x80000000,5});
        words.insert(words.end(),w.begin()+8,w.begin()+23);
        barrier();
        words.insert(words.end(),{0xc0423700,0x40100200,counters,0});
        words.resize(words.size()+64);
        words.insert(words.end(),{0xc0024600,0x139,counters,0,0xc0039f00,query_cx,0,0x80000000,3});
        words.insert(words.end(),w.begin()+8,w.begin()+23);
        words.insert(words.end(),{0xc0024600,0x139,counters+8,0,0xc0064900,0x6200514,0x40000000,
                                  counters+256,0,1,0,0});
        const std::array visibility{gpu::IndexedVisibility{counters,47}};
        auto publish_seeded = [&] {
            engine->write(base,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
            std::vector<gpu::Snapshot> snapshots;
            for (const auto& r : pass.resources) snapshots.push_back({r.address,r.bytes});
            const auto plan = gpu::plan_indexed_segments({words,snapshots},base,gpu::IndexedTailPolicy::uma);
            const auto& queue = plan.segments.front().queue;
            const auto verified = verify_scoped_offscreen_programs(*engine,shaders,pass,queue,owned,&plan);
            return commit_scoped_offscreen(*engine,mappings,vm,state,pass,queue,outputs,verified,
                descriptor,[]{return uint64_t{};},nullptr,seeds,nullptr,&plan,visibility);
        };
        auto reject_seeded = [&](std::string_view why) {
            try { (void)publish_seeded(); check(false); }
            catch (const gpu::Error& e) { check(why == e.reason); }
            catch (const std::runtime_error& e) { check(why == e.what()); }
            unchanged();
        };
        outputs[1].bytes.back() = 0xff; // original suffix, stale after acquired clear
        reject_seeded("invalid_geometry_keys");
        outputs[1].bytes.back() = 0x40;
        std::swap(seeds.front().accesses[0],seeds.front().accesses[1]);
        reject_seeded(invalid);
        std::swap(seeds.front().accesses[0],seeds.front().accesses[1]);
        words.erase(words.begin()+acquire_word,words.begin()+acquire_word+8);
        reject_seeded(invalid);
        words.insert(words.begin()+acquire_word,{0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0});
        auto& clear = std::ranges::find(pass.resources,constants,&gpu::Resource::address)->bytes;
        clear[16] = 1;
        engine->write(constants,clear);
        reject_seeded(invalid);
        clear[16] = 0;
        engine->write(constants,clear);
        auto& single_table = std::ranges::find(pass.resources,single,&gpu::Resource::address)->bytes;
        single_table[36] ^= 0x30; // Same-sized acquired page, but paired with a different CB.
        engine->write(single,single_table);
        reject_seeded(invalid);
        single_table[36] ^= 0x30;
        engine->write(single,single_table);
        const auto retired = publish_seeded();
        check(!retired.blank_flip && retired.acquires == 4 && retired.releases == 1);
        for (const auto& r : outputs) {
            auto bytes = r.bytes;
            engine->read(r.address,bytes);
            check(bytes == r.bytes);
        }
        std::array<uint8_t,256> samples{};
        engine->read(counters,samples);
        check(samples == std::bit_cast<decltype(samples)>(gpu::indexed_visibility_words(47)));
        std::array<uint8_t,8> completion{};
        engine->read(counters+256,completion);
        check(std::bit_cast<uint64_t>(completion) == 1);
    }
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
