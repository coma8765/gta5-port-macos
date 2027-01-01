// Generated owner with a checked FEX gap. No title or external image input.
#include "checkpoint/archive.hpp"
#include "cpu/native_session.hpp"
#include "cpu/fex_memory.hpp"
#include "cpu/gpu_lease.hpp"
#include "cpu/native_threads.hpp"
#include "services/scoped_map.hpp"
#include "scoped_live.hpp"
#include "queue_completion.hpp"
#include "scoped_indexed_raster_queue.hpp"
#include <array>
#include <bit>
#include <filesystem>
#include <iostream>
#include <tuple>

namespace {
using namespace ps5;
using namespace ps5::cpu;
using Clock = std::chrono::steady_clock;
#include "native_owner.inc"
constexpr uint64_t data = code + 16384, device = data + 65536;
void require(bool ok) {
    if (!ok) throw std::runtime_error("native_checkpoint_test");
}
void refuses(std::string_view reason, auto fn) {
    try { fn(); }
    catch (const std::runtime_error& e) {
        if (reason == e.what()) return;
        throw;
    }
    throw std::runtime_error("missing_checkpoint_refusal");
}
constexpr uint64_t page = 16384, split = device + 4 * page;
void allocation_checks() {
    FexMemory memory;
    auto rejects = [&](std::string_view cause, uint64_t size = page) {
        auto region = memory.checkpoint_region(split, split + size, 6);
        require(region.refusal && region.refusal == cause);
    };
    rejects("missing");
    memory.map(split, 2 * page, 6);
    rejects("partial", 3 * page);
    {
        auto lease = memory.shared_span(split, 1, false);
        rejects("retained");
    }
    std::array ranges{GpuWriteRange{split, 4}};
    memory.watch_gpu_reads(ranges);
    rejects("read_watch");
    memory.watch_gpu_reads({});
    memory.fence_gpu_pages(ranges);
    rejects("gpu_fence");
    memory.release_gpu_pages();
    memory.protect(split + page, page, 4);
    rejects("grants", 2 * page);
    auto part = memory.checkpoint_region(split + page, split + 2 * page, 4);
    require(!part.refusal && part.start == split && part.end == split + 2 * page);
    memory.unmap_data(split + page, page, []{});
    rejects("extent");
    memory.map_gpu_only(device, page);
    require(memory.map_gpu_alias(device + page, device, page));
    rejects("alias");
}

Registers seed(unsigned id) {
    return {.rip=code + 32 * id, .rsp=data + 8192, .fs=data + 4096 + id * 16,
            .rax=0xffffffff, .rdi=data, .r11=0xabc, .rdx=1, .rcx=rounds};
}
auto start() {
    auto cpu = native_arm64();
    cpu->map(code,8192,5);
    cpu->write(code,image);
    cpu->map(data,16384,6);
    cpu->map(data+16384,16384,6);
    require(cpu->create(seed(0)) == 0);
    require(arm_native_active(*cpu) && prepare_arm_session(*cpu, Clock::now()+std::chrono::seconds(5)));
    return cpu;
}
auto finish(Engine& cpu) {
    std::array<uint8_t,2> bytes{};
    require(cpu.memory().read(split + page - 1, bytes) == CopyResult::ok &&
            bytes == std::array<uint8_t,2>{19,23});
    require(cpu.memory().write(split + page, bytes) == CopyResult::protected_access &&
            cpu.memory().write(split, bytes) == CopyResult::ok);
    require(!cpu.gpu_readable(split,1) && cpu.gpu_readable(split + page,1) &&
            !cpu.gpu_writable(split + page,1) && !pin_gpu(cpu,split + page,1,false));
    auto run = [&](unsigned id) {
        const auto e = cpu.run(id,100000,Clock::now()+std::chrono::seconds(5));
        require(e.reason == Reason::service && !e.state.rcx && e.state.fs == seed(id).fs);
        auto j = cpu.jump_state(id);
        require(cpu.double_arg(id) == 1.25 + id);
        return std::tuple{e.trap_pc,e.state.rax,e.state.r11,e.state.rsp,e.state.fs,j.mxcsr,j.fpcw,
                          cpu.double_arg(id)};
    };
    auto a = run(0), b = run(1);
    require(arm_session_active(cpu) && arm_native::thread_stats(cpu).active_workers == 1);
    require(arm_native::host_id(cpu,1) != std::this_thread::get_id() &&
            arm_native::host_id(cpu,1) != std::thread::id{});
    std::array<uint8_t,4> x{}, y{};
    cpu.read(device,x);
    cpu.read(device+16384,y);
    require(x[0] == 31 && y[0] == 41 && cpu.gpu_writable(device,32768));
    require(cpu.memory().read(device,x) != CopyResult::ok);
    cpu.profile_frame(1);
    return std::tuple{a,b,x,y};
}
// Two rotated offers must survive without executing RET on the archive
// thread. A changed stack word or stale text epoch still declines at dispatch.
void scoped_returns(const std::string& path) {
    constexpr auto stub = code + 0x20000;
    constexpr auto scratch = stub + 16384;
    auto setup = [&] {
        auto cpu = native_arm64();
        cpu->map(code,8192,5);
        cpu->write(code,image);
        cpu->map(stub,4096,5);
        cpu->write(stub,std::array<uint8_t,2>{0xcc,0xc3});
        cpu->map(data,16384,6);
        cpu->map(scratch,16384,6);
        require(cpu->create(seed(0)) == 0);
        require(prepare_arm_session(*cpu,Clock::now()+std::chrono::seconds(5)));
        return cpu;
    };
    auto slot = [](unsigned id) { return data + 4096 + id * 512; };
    auto link = [&](Engine& cpu, unsigned id, uint64_t to) {
        cpu.write(slot(id),std::bit_cast<std::array<uint8_t,8>>(to));
    };
    auto run = [](Engine& cpu, unsigned id, uint64_t budget) {
        return cpu.run(id,budget,Clock::now()+std::chrono::seconds(5));
    };
    auto state = [](Engine& cpu, checkpoint::Archive& ar) {
        require(checkpoint_native(cpu,ar) == std::vector<uint64_t>{seed(0).fs,seed(1).fs});
    };
    auto consume = [&](Engine& cpu, bool changed) {
        if (changed) link(cpu,1,code);
        for (unsigned id : {1,0}) {
            auto e = run(cpu,id,2);
            const auto target = changed ? code : seed(id).rip;
            require(e.reason == Reason::budget && e.state.rip == target+2 &&
                    e.state.rsp == slot(id)+8 && !e.state.rax);
        }
        cpu.profile_frame(2);
    };
    for (bool stale : {false,true}) {
        auto cpu = setup();
        require(cpu->create(seed(1)) == 1);
        for (unsigned id : {0,1}) {
            auto regs = seed(id);
            regs.rip = stub;
            regs.rsp = slot(id);
            cpu->reset_thread(id,regs);
            link(*cpu,id,seed(id).rip);
            auto trap = run(*cpu,id,64);
            require(trap.reason == Reason::service && trap.trap_pc == stub);
            offer_scoped_return(*cpu,id,trap,seed(id).rip);
        }
        if (stale) cpu->protect_data(scratch,16384,4);
        checkpoint::Archive(true).save(path.c_str(),{},[&](auto& ar){ state(*cpu,ar); });
        consume(*cpu,false);
        cpu.reset();
        for (bool changed : {false,true}) {
            auto restored = setup();
            checkpoint::Archive(true).load(path.c_str(),{},[&](auto& ar){ state(*restored,ar); });
            consume(*restored,changed);
        }
        std::filesystem::remove(path);
    }
}

// Borrow just the version, tail and execution marker from a valid state.
// Stop at a missing presence byte, before installing any mappings.
void sparse_limits(Engine& cpu, const std::string& good, const std::string& trial) {
    std::array<uint8_t, sizeof(unsigned) + sizeof(uint64_t) + 1> header{};
    refuses("checkpoint_invalid", [&] {
        checkpoint::Archive(true).load(good.c_str(), {}, [&](auto& ar) { ar(header); });
    });
    auto probe = [&](uint64_t total, std::string_view reason) {
        checkpoint::Archive(true).save(trial.c_str(), {}, [&](auto& ar) {
            uint64_t count = 2, start = 0x100000, end = start + 65536;
            unsigned flags = 6;
            uint8_t gpu = 0;
            bool device_only = false, present = false;
            ar(header, count, start, end, flags, gpu, device_only, present);
            start = end;
            end += total - 65536;
            ar(start, end, flags, gpu, device_only);
        });
        refuses(reason, [&] {
            checkpoint::Archive(true).load(trial.c_str(), {}, [&](auto& ar) { checkpoint_native(cpu, ar); });
        });
        std::filesystem::remove(trial);
    };
    // A continuation cannot start an allocation, even in a valid envelope.
    checkpoint::Archive(true).save(trial.c_str(), {}, [&](auto& ar) {
        uint64_t count = 1, start = split, end = start + page;
        unsigned flags = 6;
        uint8_t gpu = 0, continuation = 2;
        ar(header, count, start, end, flags, gpu, continuation);
    });
    refuses("checkpoint_native_backing", [&] {
        checkpoint::Archive(true).load(trial.c_str(), {}, [&](auto& ar) { checkpoint_native(cpu, ar); });
    });
    std::filesystem::remove(trial);
    probe((4ull << 30) + 4096, "checkpoint_invalid");
    probe(12ull << 30, "checkpoint_invalid");
    probe((12ull << 30) + 4096, "checkpoint_mapping_range");

    // Cancellation in a run of absent chunks, before the missing tail.
    checkpoint::Archive(true).save(trial.c_str(), {}, [&](auto& ar) {
        uint64_t count = 1, start = 0x100000, end = start + (5ull << 30);
        unsigned flags = 6;
        uint8_t gpu = 0;
        bool device_only = false;
        std::array<uint8_t, 512> absent{};
        ar(header, count, start, end, flags, gpu, device_only, absent);
    });
    unsigned polls{};
    bool decoding{};
    refuses("cancelled", [&] {
        checkpoint::Archive(true, [&] {
            if (decoding && ++polls == 256) throw std::runtime_error("cancelled");
        }).load(trial.c_str(), {}, [&](auto& ar) {
            decoding = true;
            checkpoint_native(cpu, ar);
        });
    });
    std::filesystem::remove(trial);
}
void mapping_budgets() {
    constexpr uint64_t gib = 1ull << 30;
    for (bool extended : {false, true}) {
        for (bool native : {false, true}) {
            auto budget = checkpoint::Archive(extended).mapping_budget(native);
            const auto payload = (extended ? 4 : 2) * gib;
            const auto coverage = extended && native ? 12 * gib : payload;
            require(budget.coverage == coverage && budget.payload == payload);
            budget.map(coverage);
            budget.store(payload);
            refuses("checkpoint_mapping_payload", [&] { budget.store(1); });
            refuses("checkpoint_mapping_range", [&] { budget.map(1); });
        }
    }
}
void options() {
    using namespace runtime::live_profile;
    auto parse = [](std::string flag) {
        Checkpoints opt;
        std::string args[]{"live","image","--auto","--native-checkpoint","--checkpoint-load","file",flag};
        char* argv[7];
        for (unsigned i=0; i<7; ++i) argv[i] = args[i].data();
        return opt.parse(7,argv);
    };
    require(!parse("--unicorn") && !parse("--large-mappings") && !parse("--extended-mappings") &&
            !parse("--native-checkpoint") && parse("--validate-runtime"));
    Checkpoints opt;
    opt.native_checkpoint = true;
    opt.load = "file";
    opt.select_direct_allocations();
    opt.apply_automatic_defaults();
    require(opt.extended_mappings && opt.automatic_direct && opt.automatic_allocations &&
            opt.expanded_shader_registry() && opt.enabled() &&
            opt.apr_read_budget() == services::AprReadBudget::automatic &&
            opt.qsort_limit() == services::ScopedSort::Limit::automatic);
}
}
int main() try {
    mapping_budgets();
    options();
    allocation_checks();
    auto root = (std::filesystem::temp_directory_path() / "native-checkpoint-XXXXXX").string();
    if (!mkdtemp(root.data())) throw std::runtime_error("mkdtemp");
    struct Cleanup { std::string path; ~Cleanup(){ std::filesystem::remove_all(path); } } cleanup{root};
    using namespace runtime::live_profile;
    auto path = root + "/state";
    if (arm_runtime_available()) {
        std::cerr << "scoped_return_controls\n";
        scoped_returns(path);
        std::cerr << "scoped_return_done\n";
    }
    checkpoint::Digest identity{};
    const auto queue_file = root + "/queue";
    {
        QueueCompletion queue(3);
        auto ticket = queue.reserve(1);
        refuses("checkpoint_queue_busy",[&]{
            checkpoint::Archive(true).save(queue_file.c_str(),identity,[&](auto& ar){ queue.checkpoint(ar,1); });
        });
        queue.publish(ticket,[]{});
        auto raster = IndexedRasterQueue::after_suspend(2);
        checkpoint::Archive(true).save(queue_file.c_str(),identity,[&](auto& ar){
            queue.checkpoint(ar,1);
            raster.checkpoint(ar,2,2);
        });
    }
    {
        QueueCompletion queue(3);
        IndexedRasterQueue raster;
        checkpoint::Archive(true).load(queue_file.c_str(),identity,[&](auto& ar){
            queue.checkpoint(ar,1);
            raster.checkpoint(ar,2,2);
        });
        const auto ticket = queue.reserve(2,1);
        require(ticket.wait_ticket == 1 && ticket.slot_ticket == 1);
        gpu::SubmissionCapture next{};
        next.origin = gpu::Origin::live;
        next.queue_id = 1;
        next.sequence = 3;
        require(!raster.inherited(next).empty());
        refuses("checkpoint_raster_sequence",[&]{
            checkpoint::Archive(true).save(path.c_str(),identity,[&](auto& ar){ raster.checkpoint(ar,3,2); });
        });
    }
    std::filesystem::remove(queue_file);
    {
        auto unprepared = fexcore();
        refuses("checkpoint_native_owner",[&]{
            checkpoint::Archive(true).save(path.c_str(),identity,[&](auto& ar){
                checkpoint_native(*unprepared,ar);
            });
        });
    }
    auto state = [&](Engine& engine, checkpoint::Archive& ar) {
        auto fs = checkpoint_native(engine,ar);
        require(fs == std::vector<uint64_t>{seed(0).fs,seed(1).fs});
        services::ReservedMemory memory(false,true,true);
        memory.direct = services::ScopedDirect::large();
        memory.checkpoint_automatic(ar);
    };
    auto cold = [&](bool save) {
        auto cpu = start();
        require(cpu->create(seed(1)) == 1);
        cpu->map(split, 2 * page, 6);
        cpu->write(split + page - 1, std::array<uint8_t,2>{19,23});
        cpu->protect_data(split + page, page, 4);
        cpu->map_gpu_only(device,16384);
        cpu->map(device+32768,16384,6);
        cpu->map_gpu_only(device+49152,16384);
        cpu->map(device+16384,16384,6);
        cpu->protect_gpu_only(device+16384,16384);
        cpu->write(device,std::array<uint8_t,1>{31});
        cpu->write(device+16384,std::array<uint8_t,1>{41});
        for (unsigned id : {0,1}) {
            auto e = cpu->run(id,4,Clock::now()+std::chrono::seconds(5));
            require(e.reason == Reason::budget && e.state.rip == seed(id).rip && e.state.rcx == rounds-1);
            cpu->set_double_result(id,1.25+id);
        }
        auto host = arm_native::host_id(*cpu,1);
        if (save) {
            checkpoint::Archive(true).save(path.c_str(),identity,[&](auto& ar){ state(*cpu,ar); });
            require(arm_native::host_id(*cpu,1)==host);
            auto rejected = [&] {
                refuses("checkpoint_native_allocation", [&] {
                    checkpoint::Archive(true).save(path.c_str(),identity,[&](auto& ar){ state(*cpu,ar); });
                });
            };
            bool retired{};
            require(cpu->defer_gpu_writes(std::array{GpuWriteRange{device,4}}, [&]{ retired=true; }));
            rejected();
            require(!retired);
            cpu->finish_gpu_writes();
            require(retired);
            const auto extra = split + 2 * page;
            cpu->map(extra, 2 * page, 6);
            cpu->unmap_data(extra + page, page);
            rejected();
            cpu->unmap_data(extra, page);
            cpu->map_gpu_only(extra, page);
            require(cpu->map_gpu_alias(extra + page, extra, page));
            cpu->write(extra, std::array<uint8_t,1>{59});
            rejected();
            std::array<uint8_t,1> value{};
            cpu->read(extra + page, value);
            require(value.front() == 59);
            require(cpu->unmap_gpu_aliases(std::array{extra,extra + page}, page));
            cpu->map(extra, 2 * page, 6);
            cpu->protect_gpu_only(extra, page);
            rejected();
            cpu->unmap_data(extra, page);
            cpu->unmap_data(extra + page, page);
        }
        return finish(*cpu);
    };
    const auto expected = cold(false);
    require(cold(true)==expected);
    auto restored = start();
    sparse_limits(*restored, path, root+"/sparse");
    restored->write(data+16384,std::array<uint8_t,1>{17});
    checkpoint::Archive(true).load(path.c_str(),identity,[&](auto& ar){ state(*restored,ar); });
    require(arm_native::thread_stats(*restored).active_workers == 0 && finish(*restored)==expected);
    for (auto address : {data+16384, device+32768, device+49152}) {
        std::array<uint8_t,1> value{99};
        restored->read(address,value);
        require(!value.front());
    }
    identity[0] = 1;
    refuses("checkpoint_incompatible",[&]{
        checkpoint::Archive(true).load(path.c_str(),identity,[](auto&){ throw std::runtime_error("decoded"); });
    });
    refuses("checkpoint_publish",[&]{ checkpoint::Archive(true).save(path.c_str(),identity,[](auto&){}); });
    bool cancel{};
    refuses("cancelled",[&]{
        checkpoint::Archive(true,[&]{ if (cancel) throw std::runtime_error("cancelled"); })
            .save((root+"/cancel").c_str(),identity,[&](auto&){ cancel=true; });
    });
    require(std::distance(std::filesystem::directory_iterator(root),{})==1);
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
