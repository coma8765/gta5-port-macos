#include "runtime/direct_service_calls.hpp"
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

#ifdef PS5_ARM_NATIVE_READ_STATS
namespace ps5::cpu {
uint64_t privileged_text_reads_for_test(const Engine&);
uint64_t shared_data_writes_for_test(const Engine&);
}
#endif

using namespace ps5;
namespace {
void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}

void shared_reads(bool enabled) {
    using cpu::CopyResult;
    using Word = std::array<uint8_t,8>;
    setenv("PS5_EXPERIMENT_ARM_NATIVE", enabled ? "1" : "0", 1);
    auto engine = cpu::fexcore();
    cpu::enable_native_instruction_guard(*engine);
    constexpr uint64_t data = 0x744000, split = data+16384, adjacent = split+16384;
    constexpr uint64_t tail = adjacent+4096, code = tail+8192, hidden = code+4096;
    auto& memory = engine->memory();
    engine->map(data,32768,6);
    engine->map(adjacent,4096,6);
    engine->map_tail(tail,11);
    engine->map(code,4096,5);
    engine->map(hidden,4096,1);
    std::array<uint8_t,32768> source{}, copy{};
    for (size_t i = 0; i < source.size(); ++i) source[i] = uint8_t(i*31 + i/4096);
    engine->write(data,source);
    engine->protect_data(data,16384,6);
    engine->protect_data(split,16384,4);
    check(memory.read(data,copy) == CopyResult::ok && copy == source,"mixed full read");
    check(memory.write(split,Word{}) == CopyResult::protected_access,"read granted write");
    auto get = [&](uint64_t at) {
        Word bytes{};
        check(memory.read(at,bytes) == CopyResult::ok,"checked host read");
        return std::bit_cast<uint64_t>(bytes);
    };
    auto put = [&](uint64_t at, uint64_t value) {
        engine->write(at,std::bit_cast<Word>(value));
    };
    for (auto at : {data+4093,split-3,adjacent-3,tail-3,tail+3,code+4096-8}) {
        put(at,1);
        check(get(at) == 1,"shared or fallback read");
        put(at,2);
        check(get(at) == 2,"stale shared read");
    }
    const Word sentinel{3,4,5,6,7,8,9,10};
    auto bytes = sentinel;
    check(memory.read(tail+4,bytes) == CopyResult::unmapped && bytes == sentinel,"tail overrun");
    check(memory.read(UINT64_MAX-3,bytes) == CopyResult::overflow && bytes == sentinel,"wrapped read");
    check(memory.read(UINT64_MAX,{}) == CopyResult::ok,"empty read");
    put(hidden,42);
    check(memory.read(hidden,bytes) == CopyResult::protected_access && bytes == sentinel,"execute only");
    engine->read(hidden,bytes);
    check(std::bit_cast<uint64_t>(bytes) == 42,"privileged host read");

    // A guest poll may observe a provisional value. A host read must
    // retire exactly once, restoring the old word before the callback.
    constexpr uint64_t ticket = data+128;
    engine->write(code,std::array<uint8_t,4>{0x48,0x8b,7,0xcc}); // mov rax,[rdi]; int3
    const auto thread = engine->create({.rip=code,.rdi=ticket});
    put(ticket,11);
    check(get(ticket) == 11,"ticket warmup");
    unsigned joins = 0;
    const cpu::GpuWriteRange fence{ticket,8,12};
    check(engine->defer_gpu_writes({&fence,1},[&] {
        ++joins;
        check(get(ticket) == 11,"provisional value inside callback");
        put(ticket,13);
    }),"virtual fence");
    const auto poll = engine->run(thread,64,std::chrono::steady_clock::now()+std::chrono::seconds(3));
    check(poll.reason == cpu::Reason::service && poll.state.rax == 12 && !joins,"guest ticket poll");
    (void)get(ticket+8);
    check(!joins && get(ticket) == 13 && joins == 1,"host ticket publication");
    engine->finish_gpu_writes();
    check(joins == 1,"duplicate retirement");
}

void shared_writes(bool enabled) {
    using cpu::CopyResult;
    using Word = std::array<uint8_t,8>;
    setenv("PS5_EXPERIMENT_ARM_NATIVE", enabled ? "1" : "0", 1);
    auto engine = cpu::fexcore();
    cpu::enable_native_instruction_guard(*engine);
    auto& memory = engine->memory();
    constexpr uint64_t data = 0x784000, split = data+16384, adjacent = split+16384;
    constexpr uint64_t tail = adjacent+4096, code = tail+4096, rwx = code+4096, wo = rwx+4096;
    constexpr uint64_t first = 0x1122334455667788ull, next = 0x8877665544332211ull;
    engine->map(data,32768,6);
    engine->map(adjacent,4096,6);
    engine->map_tail(tail,11);
    engine->map(code,4096,5);
    engine->map(rwx,4096,7);
    engine->map(wo,4096,2);
    auto get = [&](uint64_t at) {
        Word bytes{};
        engine->read(at,bytes);
        return std::bit_cast<uint64_t>(bytes);
    };
    auto route = [&]([[maybe_unused]] bool eligible, auto action) {
#ifdef PS5_ARM_NATIVE_READ_STATS
        const auto before = cpu::shared_data_writes_for_test(*engine);
#endif
        action();
#ifdef PS5_ARM_NATIVE_READ_STATS
        check(cpu::shared_data_writes_for_test(*engine) == before + (enabled && eligible),
              "shared write route");
#endif
    };
    auto put = [&](uint64_t at, uint64_t value, bool eligible, bool privileged = false) {
        route(eligible,[&] {
            auto bytes = std::bit_cast<Word>(value);
            if (privileged) engine->write(at,bytes);
            else check(memory.write(at,bytes) == CopyResult::ok,"checked host write");
        });
        check(get(at) == value,"shared write bytes");
    };
    auto reject = [&](uint64_t at, CopyResult expected) {
        route(false,[&] { check(memory.write(at,Word{}) == expected,"checked write permission"); });
    };
    put(data+4093,first,true,true);
    put(split,first,true);
    put(adjacent-3,first,false); // Two adjacent shared allocations.
    put(tail-3,next,false);
    put(tail+3,first,false);
    reject(tail+4,CopyResult::unmapped);
    check(get(tail+3) == first,"partial tail changed");
    reject(UINT64_MAX-3,CopyResult::overflow);
    route(false,[&] { check(memory.write(UINT64_MAX,{}) == CopyResult::ok,"empty write"); });
    put(rwx,first,false);
    put(wo,next,false);
    Word hidden{};
    check(memory.read(wo,hidden) == CopyResult::protected_access && hidden == Word{},"write granted read");

    // Warm both guest translations. An immutable code rewrite must still
    // invalidate the cached bytes and any translation of the old program.
    constexpr Word ops{0x48,0x8b,7,0xcc,0x48,0x89,7,0xcc}; // load; trap; store; trap
    put(code,std::bit_cast<uint64_t>(ops),false,true);
    auto run = [&](uint64_t pc, uint64_t at) {
        const auto id = engine->create({.rip=pc,.rax=next,.rdi=at});
        return engine->run(id,64,std::chrono::steady_clock::now()+std::chrono::seconds(3));
    };
    auto load = [&](uint64_t at, uint64_t expected) {
        const auto exit = run(code,at);
        check(exit.reason == cpu::Reason::service && exit.trap_pc == code+3 &&
              exit.state.rax == expected && exit.state.rdi == at,"guest observed stale data or code");
    };
    load(split,first);
    check(run(code+4,split).reason == cpu::Reason::service && get(split) == next,"guest store");
    engine->protect_data(data,16384,6);
    engine->protect_data(split,16384,4);
    put(split-3,first,false,true); // Privileged crossing still uses the backend.
    reject(split-3,CopyResult::protected_access);
    check(get(split-3) == first,"partial protected write");
    put(split,first,false,true);
    reject(split,CopyResult::protected_access);
    const auto denied = run(code+4,split);
    check(denied.reason == cpu::Reason::fault && denied.detail == "write_protected" &&
          denied.fault_address == split && get(split) == first,"stale writable translation");
    engine->protect_data(split,16384,6);
    put(split-3,next,true);
    put(split,next,true);
    load(split,next);
    auto replacement = ops;
    replacement[1] = 0x8d; // lea rax,[rdi]
    reject(code,CopyResult::protected_access);
    put(code,std::bit_cast<uint64_t>(replacement),false,true);
    load(split,split);
    put(code,std::bit_cast<uint64_t>(ops),false,true);

    // Poll provisionally, then publish before the host overwrite. An
    // unrelated same-page write must preserve the pending ticket.
    constexpr uint64_t ticket = data+128;
    const cpu::GpuWriteRange fence{ticket,8,12};
    put(ticket,11,true);
    unsigned joins = 0;
    check(engine->defer_gpu_writes({&fence,1},[&] {
        ++joins;
        check(get(ticket) == 11,"ticket not restored before host write");
        put(ticket,13,true);
    }),"write fence");
    load(ticket,12);
    const auto* pages = std::getenv("PS5_FEX_GPU_PAGES");
    put(ticket+8,first,pages && std::string_view(pages) != "1");
    check(!joins,"disjoint write retired GPU work");
    check(memory.write(ticket,std::bit_cast<Word>(next)) == CopyResult::ok &&
          joins == 1 && get(ticket) == next,"host write publication order");
    engine->finish_gpu_writes();
    load(ticket,next);
    check(engine->defer_gpu_writes({&fence,1},[&] {
        ++joins;
        check(get(ticket) == next,"mutation before GPU failure");
        throw std::runtime_error("failed publication");
    }),"failing write fence");
    for (auto at : {ticket,split}) route(false,[&] {
        try { engine->write(at,Word{}); }
        catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) == "failed publication") return;
            throw;
        }
        throw std::runtime_error("GPU failure suppressed by write");
    });
    check(joins == 2,"repeated retirement after failure");
}

void privileged_reads(bool enabled) {
    using Word = std::array<uint8_t,8>;
    setenv("PS5_EXPERIMENT_ARM_NATIVE", enabled ? "1" : "0", 1);
    auto engine = cpu::fexcore();
    cpu::enable_native_instruction_guard(*engine);
    constexpr uint64_t data = 0x764000, code = data+16384, wx = code+8192;
    engine->map(data,16384,6);
    engine->protect_data(data,16384,6);
    engine->map(code,8192,1);
    engine->map(wx,4096,3); // Executable and writable, no data read.
    engine->map(wx+4096,4096,2);
    cpu::create_constructor(*engine,{.rip=code});
    const Word first{1,2,3,4,5,6,7,8}, next{9,10,11,12,13,14,15,16};
    auto read = [&](uint64_t address, const Word& expected, [[maybe_unused]] bool eligible) {
#ifdef PS5_ARM_NATIVE_READ_STATS
        const auto before = cpu::privileged_text_reads_for_test(*engine);
#endif
        Word bytes{};
        engine->read(address,bytes);
        check(bytes == expected,"wrong privileged read");
#ifdef PS5_ARM_NATIVE_READ_STATS
        check(cpu::privileged_text_reads_for_test(*engine) == before + (enabled && eligible),
              "privileged text route");
#endif
    };
    for (auto address : {code, code+4096-8, code+4096, code+8192-8}) {
        engine->write(address,first);
        read(address, first, true);
        engine->write(address,next);
        read(address, next, true);
        auto bytes = first;
        check(engine->memory().read(address,bytes) == cpu::CopyResult::protected_access && bytes == first,
              "privileged text leaked to guest");
        check(engine->memory().write(address,first) == cpu::CopyResult::protected_access,
              "privileged text changed guest writes");
    }
    for (auto address : {code+4096-4, wx-4, wx, wx+4096}) {
        engine->write(address,first);
        read(address, first, false);
    }
    const cpu::GpuWriteRange invalid{code,8}, fence{data,8};
    check(!engine->defer_gpu_writes({&invalid,1},[] {}),"executable GPU write");
    unsigned joined = 0;
    check(engine->defer_gpu_writes({&fence,1},[&] {
        ++joined;
        engine->write(data,first);
    }),"privileged defer");
    read(code, next, true);
    check(!joined,"unrelated text retired GPU work");
    read(data, first, false);
    check(joined == 1,"missing publication");
    check(engine->defer_gpu_writes({&fence,1},[] { throw std::runtime_error("failed publication"); }),
          "privileged defer failure");
    for (auto address : {data, code}) {
        bool failed = false;
        auto bytes = first;
        try { engine->read(address,bytes); }
        catch (const std::runtime_error& e) { failed = std::string_view(e.what()) == "failed publication"; }
        check(failed && bytes == first,"publication failure hidden by text read");
    }
}

void guards(bool enabled) {
    setenv("PS5_EXPERIMENT_ARM_NATIVE", enabled ? "1" : "0", 1);
    auto engine = cpu::fexcore();
    cpu::enable_native_instruction_guard(*engine);
    constexpr uint64_t code = 0x640000, unreadable = code+8192, data = code+16384;
    constexpr uint64_t slot = data+8, rsp = data+40, tail = data+16384;
    engine->map(code,8192,5);
    engine->map(unreadable,4096,1);
    engine->map(data,16384,6);
    engine->protect_data(data,16384,6);
    engine->map_tail(tail,11);
    auto put = [&](uint64_t where, uint64_t value) {
        engine->write(where,std::bit_cast<std::array<uint8_t,8>>(value));
    };
    engine->write(code,std::array<uint8_t,3>{0xcc,0xc3,0xcc});
    put(slot,code);
    put(rsp,code+2);
    runtime::DirectServiceCalls reads(*engine,code,code+4096);
    auto* provider = cpu::native_service_text(*engine);
    check(bool(provider) == enabled,"provider gate");
    auto fast = [&](uint64_t address, size_t size) {
        std::array<uint8_t,8> empty{}, copy{};
        const bool hit = provider && provider->read_service_operand(address,std::span(copy).first(size));
        if (!hit) check(copy == empty,"partial fast read on miss");
        return hit;
    };
    auto compare = [&](uint64_t address, size_t size) {
        std::array<uint8_t,8> a{}, b{};
        const auto expected = engine->memory().read(address,std::span(a).first(size));
        check(reads.read(address,std::span(b).first(size)) == expected && a == b,"checked read mismatch");
    };
    auto good = [&] { return runtime::service_guard::slot_and_stub(reads,slot,code); };
    auto ret = [&] { return runtime::service_guard::stack_word(reads,rsp); };
    auto deadline = [] { return std::chrono::steady_clock::now()+std::chrono::seconds(3); };
    check(!fast(slot,8),"pre-context operand");
    const auto id = engine->create({.rip=code,.rsp=rsp});
    const auto worker = engine->create({.rip=code,.rsp=rsp});
    check(!fast(slot,8),"pre-service operand");
    const auto trap = engine->run(id,64,deadline());
    check(trap.reason == cpu::Reason::service,"service entry");
    check(fast(rsp,8) == enabled && fast(slot,8) == enabled && fast(code,2) == enabled,"fast gate");
    check(good() && ret() == code+2,"live operands");
    put(slot,code+1);
    check(!good(),"stale slot");
    put(slot,code);
    engine->write(code+1,std::array<uint8_t,1>{0x90});
    check(!good(),"stale stub");
    engine->write(code+1,std::array<uint8_t,1>{0xc3});
    put(rsp,code+4);
    check(good() && ret() == code+4,"stale stack");
    put(rsp,code+2);
    put(data+4093,0x12345678);
    put(tail,0x12345678);
    for (uint64_t address : {unreadable, unreadable-1, data+4093, tail, tail+4, tail+4096, UINT64_MAX-2}) {
        check(!fast(address,8),"unsupported fast read");
        compare(address,8);
    }
    check(!fast(slot,4),"wrong width");
    compare(slot,4);
    compare(slot,0);
    for (size_t size : {2,8})
        for (uint64_t i=0; i<4096; ++i) compare(data+i,size);
    engine->protect_data(data,16384,4);
    check(good() && fast(slot,8) == enabled,"read-only mapping");
    engine->protect_data(data,16384,6);
    const cpu::GpuWriteRange fence{slot,8};
    bool joined = false;
    check(engine->defer_gpu_writes({&fence,1},[&] { joined = true; put(slot,code+1); }),"defer");
    check(!fast(slot,8) && !joined,"fenced read");
    check(ret() == code+2 && !joined,"unrelated read retired GPU");
    check(!good() && joined,"publication order");
    put(slot,code);
    check(good() && fast(slot,8) == enabled,"restored slot");
    // An invalid slot must short-circuit before touching a fenced stub.
    const cpu::GpuWriteRange stub{data+4096,2};
    joined = false;
    check(engine->defer_gpu_writes({&stub,1},[&] {
        joined = true;
        engine->write(stub.address,std::array<uint8_t,2>{0xcc,0xc3});
    }),"defer stub");
    check(!runtime::service_guard::slot_and_stub(reads,slot,stub.address) && !joined,"speculative stub read");
    put(slot,stub.address);
    check(runtime::service_guard::slot_and_stub(reads,slot,stub.address) && joined,"stub visibility");
    put(slot,code);
    const auto stopped = engine->try_checked_service_ret(id,64,deadline(),code+2,trap);
    if (!stopped) check(engine->run(id,64,deadline(),code+2).reason == cpu::Reason::stopped,"guest RET");
    else check(stopped->reason == cpu::Reason::stopped,"checked RET");
    check(!fast(slot,8),"not paused at service");
    check(engine->run(worker,64,deadline()).reason == cpu::Reason::service,"worker trap");
    check(good() && fast(slot,8) == enabled,"worker to owner");
    check(engine->run(worker,64,deadline(),code+2).reason == cpu::Reason::stopped,"worker RET");
    check(!fast(slot,8),"worker pause leaked");
    check(engine->run(id,64,deadline()).reason == cpu::Reason::service,"second trap");
    check(engine->defer_gpu_writes({&fence,1},[] { throw std::runtime_error("failed publication"); }),"defer failure");
    for (auto address : {slot,rsp}) {
        check(!fast(address,8),"failed fence fast read");
        bool failed = false;
        try { runtime::service_guard::stack_word(reads,address); }
        catch (const std::runtime_error& e) { failed = std::string_view(e.what()) == "failed publication"; }
        check(failed,"suppressed GPU failure");
    }
}

void test(bool enabled) {
    setenv("PS5_EXPERIMENT_ARM_NATIVE", enabled ? "1" : "0", 1);
    auto engine = cpu::fexcore();
    cpu::enable_native_instruction_guard(*engine);
    constexpr uint64_t base = 0x340000, plt = base+32, ret = base+4098, slot = base+16384;
    engine->map(base,8192,5);
    engine->map(base+8192,4096,7);  // writable executable
    engine->map(base+12288,4096,1); // execute only
    engine->map(slot,16384,6);
    engine->protect_data(slot,16384,6);
    auto install = [&](uint64_t r, uint64_t p, uint64_t s) {
        std::array<uint8_t,5> call{0xe8};
        std::array<uint8_t,6> jump{0xff,0x25};
        const auto a = int32_t(p-r), b = int32_t(s-(p+6));
        std::memcpy(call.data()+1,&a,4);
        std::memcpy(jump.data()+2,&b,4);
        engine->write(r-5,call);
        engine->write(p,jump);
    };
    install(ret,plt,slot);
    runtime::DirectServiceCalls calls(*engine,base,slot);
    calls.remember(ret,slot);
    check(!calls.known(ret,slot), "pre-context admission");
    cpu::create_constructor(*engine,{.rip=base});
    calls.remember(ret,slot);
    check(calls.known(ret,slot) == enabled, "flag gate");
    if (!enabled) return;
    check(!calls.known(ret,slot+8) && !calls.known(ret+1,slot), "wrong key");
    // Neither mutable slot contents nor stub bytes are part of the proof.
    engine->write(slot,std::array<uint8_t,8>{1});
    check(calls.known(ret,slot), "mutable data invalidated immutable code");
    engine->write(ret-5,std::array<uint8_t,1>{0xe9});
    check(!calls.known(ret,slot), "stale call");
    calls.remember(ret,slot);
    check(!calls.known(ret,slot), "invalid call");
    install(ret,plt,slot);
    calls.remember(ret,slot);
    check(calls.known(ret,slot), "restored call");
    engine->write(plt+1,std::array<uint8_t,1>{0x15});
    check(!calls.known(ret,slot), "stale jump");
    calls.remember(ret,slot);
    check(!calls.known(ret,slot), "invalid jump");
    install(ret,plt,slot+8);
    calls.remember(ret,slot);
    check(!calls.known(ret,slot), "wrong displacement");

    for (const auto page : {base+8192,base+12288}) {
        install(page+16,plt,slot);
        calls.remember(page+16,slot);
        check(!calls.known(page+16,slot), "mutable or unreadable call");
        install(ret,page+32,slot);
        calls.remember(ret,slot);
        check(!calls.known(ret,slot), "mutable or unreadable jump");
    }
    install(ret,plt,slot);
    runtime::DirectServiceCalls narrow(*engine,plt+1,slot);
    narrow.remember(ret,slot);
    check(!narrow.known(ret,slot), "jump outside image");
    calls.remember(ret,slot);
    check(calls.known(ret,slot), "restored jump");
    bool joined = false;
    const cpu::GpuWriteRange fence{slot,8};
    check(engine->defer_gpu_writes({&fence,1}, [&] { joined = true; }), "fence rejected");
    check(!calls.known(ret,slot), "hit during deferred writes");
    runtime::DirectServiceCalls cold(*engine,base,slot);
    cold.remember(ret,slot);
    check(!joined, "proof retired GPU");
    engine->finish_gpu_writes();
    check(joined && calls.known(ret,slot) && !cold.known(ret,slot), "GPU lifecycle");
    engine->protect_data(slot,16384,4);
    check(!calls.known(ret,slot), "stale generation");
}
}

int main() try {
    shared_reads(false);
    shared_reads(true);
    shared_writes(false);
    shared_writes(true);
    privileged_reads(false);
    privileged_reads(true);
    test(false);
    test(true);
    guards(false);
    guards(true);
} catch (const std::exception& e) {
    std::fprintf(stderr,"native_service_calls %s\n",e.what());
    return 1;
}
