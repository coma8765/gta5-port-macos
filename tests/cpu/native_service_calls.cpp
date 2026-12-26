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

void pending_calls(bool enabled) {
    using cpu::GpuWriteRange;
    using runtime::service_guard::slot_and_stub;
    using runtime::service_guard::stack_word;
    setenv("PS5_EXPERIMENT_ARM_NATIVE", enabled ? "1" : "0", 1);
    auto engine = cpu::fexcore();
    cpu::enable_native_instruction_guard(*engine);
    constexpr uint64_t base = 0x584000, ret = base+0x15, plt = base+0x20, trap = base+0x200;
    constexpr uint64_t data = base+0x4000, slot = data+64, rsp = data+128, stub = data+4096;
    engine->map(base,4096,5);
    engine->map(data,16384,6);
    engine->protect_data(data,16384,6);
    // CALL plt, then JMP [RIP+disp32] through the mutable slot.
    static_assert(plt-ret == 11 && slot-(plt+6) == 0x401a);
    engine->write(ret-5,std::array<uint8_t,5>{0xe8,11,0,0,0});
    engine->write(plt,std::array<uint8_t,6>{0xff,0x25,0x1a,0x40,0,0});
    engine->write(trap,std::array<uint8_t,2>{0xcc,0xc3});
    auto put = [&](uint64_t addr, uint64_t value) {
        engine->write(addr,std::bit_cast<std::array<uint8_t,8>>(value));
    };
    put(slot,trap);
    put(rsp,ret);
    const auto id = engine->create({.rip=trap,.rsp=rsp});
    const auto exit = engine->run(id,64,std::chrono::steady_clock::now()+std::chrono::seconds(3));
    check(exit.reason == cpu::Reason::service,"pending proof service entry");
    runtime::DirectServiceCalls warm(*engine,base,data), cold(*engine,base,data);
    warm.remember(ret,slot);
    auto known = [&] { return warm.known(ret,slot); };
    check(known() == enabled && slot_and_stub(warm,slot,trap),"pending proof setup");

    // Both neighbors touch the slot's page but neither touches its bytes.
    // Page fences may decline a fast operand read, never the proof itself.
    const std::array neighbors{GpuWriteRange{slot+8,8},GpuWriteRange{slot-8,8}};
    unsigned joins = 0;
    check(engine->defer_gpu_writes(neighbors,[&] { ++joins; }),"defer neighbors");
    cold.remember(ret,slot);
    check(!cold.known(ret,slot) && known() == enabled && !warm.known(ret,slot+8) &&
          !warm.known(ret+1,slot),"wrong warm or cold decision");
    put(slot,trap+1);
    check(known() == enabled && !slot_and_stub(warm,slot,trap),"proof cached slot value");
    put(slot,trap);
    check(slot_and_stub(warm,slot,trap) && stack_word(warm,rsp) == ret && !joins,
          "unrelated guards retired work");
    engine->finish_gpu_writes();
    check(joins == 1 && known() == enabled && !cold.known(ret,slot),"cold proof installed while pending");

    // One byte at either edge is enough to deny a warm hit. The guard,
    // not the lookup, must publish the changed byte before using the slot.
    for (auto range : {GpuWriteRange{slot-1,2},GpuWriteRange{slot+7,2},
                       GpuWriteRange{slot,8},GpuWriteRange{slot,8,42}}) {
        const auto before = joins;
        check(engine->defer_gpu_writes({&range,1},[&] {
            ++joins;
            engine->write(range.address > slot ? slot+7 : slot,std::array<uint8_t,1>{1});
        }),"defer overlapping slot");
        check(!known() && joins == before,"overlap lookup admitted or published");
        check(!slot_and_stub(warm,slot,trap) && joins == before+1,"slot publication bypassed");
        engine->finish_gpu_writes();
        check(joins == before+1 && known() == enabled,"proof lost after publication");
        put(slot,trap);
    }
    const GpuWriteRange stack{rsp,8}, target{stub,2};
    const auto before = joins;
    check(engine->defer_gpu_writes({&stack,1},[&] { ++joins; put(rsp,ret+1); }),"defer stack");
    check(known() == enabled && joins == before,"stack changed proof");
    check(stack_word(warm,rsp) == ret+1 && joins == before+1,"stale stack word");
    engine->write(stub,std::array<uint8_t,2>{0xcc,0xc3});
    check(engine->defer_gpu_writes({&target,1},[&] {
        ++joins;
        engine->write(stub,std::array<uint8_t,2>{0xcc,0x90});
    }),"defer dynamic stub");
    check(known() == enabled && !slot_and_stub(warm,slot,stub) && joins == before+1,
          "speculative stub access");
    put(slot,stub);
    check(known() == enabled && !slot_and_stub(warm,slot,stub) && joins == before+2,
          "stale dynamic stub");

    check(engine->defer_gpu_writes(neighbors,[&] { ++joins; }),"defer text rewrite");
    engine->write(plt+1,std::array<uint8_t,1>{0x15});
    check(!known() && joins == before+2,"stale text epoch during publication");
    engine->write(plt+1,std::array<uint8_t,1>{0x25});
    warm.remember(ret,slot);
    check(!known() && joins == before+2,"reproved pending text");
    engine->finish_gpu_writes();
    check(!known() && joins == before+3,"restoring bytes revived a stale proof");
    put(slot,trap);
    warm.remember(ret,slot);
    check(engine->defer_gpu_writes(neighbors,[&] {
        ++joins;
        throw std::runtime_error("publication error");
    }),"defer failure");
    check(known() == enabled && joins == before+3,"premature failure callback");
    auto failed = [](auto action) {
        try { action(); }
        catch (const std::runtime_error& e) { return std::string_view(e.what()) == "publication error"; }
        return false;
    };
    check(failed([&] { engine->finish_gpu_writes(); }) && !known() &&
          failed([&] { slot_and_stub(warm,slot,trap); }) && joins == before+4,"hidden GPU failure");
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
    privileged_reads(false);
    privileged_reads(true);
    test(false);
    test(true);
    pending_calls(false);
    pending_calls(true);
    guards(false);
    guards(true);
} catch (const std::exception& e) {
    std::fprintf(stderr,"native_service_calls %s\n",e.what());
    return 1;
}
