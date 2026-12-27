#pragma once
#include "services/constructors.hpp"

#include <bit>

static void constructor_service_checks() {
    using namespace ps5;
    using Word = std::array<uint8_t, 8>;
    constexpr uint64_t trap = 0x5000;
    auto engine = cpu::unicorn();
    engine->map(0x1000, 4096, 5);
    engine->map(0x2000, 8192, 6);
    engine->map(trap, 4096, 5);
    engine->write(0x1000, std::array<uint8_t, 15>{
        0x66, 0x0f, 0x6e, 0xc7,           // movd xmm0, edi
        0x66, 0x0f, 0x6e, 0xce,           // movd xmm1, esi
        0xff, 0x15, 0xf2, 0x0f, 0, 0,     // call *0x2000
        0xcc});
    engine->write(0x2000, std::bit_cast<Word>(trap));
    engine->write(trap, std::array<uint8_t, 2>{0xcc, 0xc3});
    auto word = [&](uint64_t address) {
        Word bytes{};
        engine->read(address, bytes);
        return std::bit_cast<uint64_t>(bytes);
    };
    services::ConstructorServices services;
    auto binding = [&](std::string nid) {
        loader::Binding b;
        b.symbol = nid + "#B#C";
        b.required = {"libc.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
        b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
        b.decision = loader::BindingDecision::bound;
        b.type = 7;
        b.value = trap;
        b.target = 0x2000;
        return b;
    };
    auto call = [&](std::string nid, uint64_t dest, uint64_t arg, uint64_t count,
                    uint64_t result, std::string_view error = {}, services::ConstructorServices* restart = nullptr) {
        const auto b = binding(nid);
        auto thread = engine->create({.rip = 0x1000, .rsp = 0x3000, .rax = 99,
                                      .rdi = dest, .rsi = arg, .rdx = count});
        auto run = [&] {
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            return engine->run(thread, 16, deadline);
        };
        auto event = run();
        if (event.reason != cpu::Reason::service || event.trap_pc != trap)
            throw std::runtime_error("missing constructor service");
        try {
            (restart ? *restart : services).invoke(*engine, thread, b, event.state, trap);
        } catch (const std::runtime_error& e) {
            if (error.empty() || e.what() != error) throw;
            if (engine->run(thread, 0, std::chrono::steady_clock::time_point::max()).state.rax != 99)
                throw std::runtime_error("modified rejected result");
            return;
        }
        if (!error.empty()) throw std::runtime_error("accepted invalid constructor call");
        if (nid == "1D0H2KNjshE" && engine->scalar_args(thread) != std::array<float, 2>{8, 3})
            throw std::runtime_error("wrong powf result");
        auto ret = run();
        if (ret.reason != cpu::Reason::service || ret.trap_pc != 0x100e ||
            ret.state.rsp != 0x3000 || ret.state.rax != result)
            throw std::runtime_error("wrong constructor return");
    };

    call("8zTFvBIAIN8", 0x3ff8, 0x1aa, 8, 0x3ff8);
    call("8zTFvBIAIN8", 0x3ff8, 0, 9, 0, "memset_write_denied");
    call("8zTFvBIAIN8", 0x3ff8, 0, 1048577, 0, "memset_limit");
    engine->write(trap + 1, std::array<uint8_t, 1>{0x90});
    call("8zTFvBIAIN8", 0x3ff8, 0, 8, 0, "invalid_constructor_trap");
    engine->write(trap + 1, std::array<uint8_t, 1>{0xc3});
    call("unknown_nid", 0x3ff8, 0, 8, 0, "invalid_constructor_binding");
    call("YaHc3GS7y7g", 0x3ffc, 2, 0, 0, "invalid_scoped_cxx_write");
    call("YaHc3GS7y7g", 0x3ff8, 4, 0, 0, "unsupported_scoped_mutex_type");
    if (word(0x3ff8) != 0xaaaaaaaaaaaaaaaa) throw std::runtime_error("partial service write");
    call("YaHc3GS7y7g", 0x3ff8, 2, 0, 0);
    call("YaHc3GS7y7g", 0x3ff8, 2, 0, 0, "invalid_scoped_mutex_init");
    call("YaHc3GS7y7g", 0x3ff0, 2, 0, 0);
    const auto first = word(0x3ff8), second = word(0x3ff0);
    if (!first || !second || first == second) throw std::runtime_error("mutex handle leak");
    auto lock = binding("iS4aWbUonl0"), unlock = binding("gTuXQwP9rrs");
    if (!services::mutex_lock_binding(lock, trap) || !services::mutex_unlock_binding(unlock, trap) ||
        services::mutex_unlock_binding(lock, trap) || services::mutex_lock_binding(unlock, trap))
        throw std::runtime_error("mutex binding mismatch");
    lock.deferred = true;
    unlock.required.module = "other.prx";
    if (services::mutex_lock_binding(lock, trap) || services::mutex_unlock_binding(unlock, trap))
        throw std::runtime_error("invalid mutex binding accepted");

    auto mutex = [&](services::ConstructorServices& registry, uint64_t fs, uint64_t address,
                     bool release, std::string_view error = {}, uint64_t result = 0) {
        try {
            if (registry.mutex(engine->memory(), fs, address, release) != result)
                throw std::runtime_error("wrong mutex result");
        } catch (const std::runtime_error& e) {
            if (error.empty() || error != e.what()) throw;
            return;
        }
        if (!error.empty()) throw std::runtime_error("invalid mutex operation accepted");
    };
    services::ConstructorServices other;
    mutex(other, 0, 0x3ff8, false, "invalid_scoped_mutex");
    mutex(services, 0, 0x3ffc, false, "invalid_scoped_cxx_read");
    mutex(services, 0, 0x3ff8, true); // unlocked and foreign unlocks are no-ops
    mutex(services, 0, 0x3ff8, false);
    mutex(services, 0, 0x3ff8, false, {}, 3);
    constexpr uint64_t worker = 1ull << 32;
    mutex(services, worker, 0x3ff0, false);
    mutex(services, worker, 0x3ff8, true);
    mutex(services, worker, 0x3ff8, false, "scoped_lock_wait");
    for (uint64_t handle : std::array<uint64_t, 3>{0, second, UINT64_MAX}) {
        engine->write(0x3ff8, std::bit_cast<Word>(handle));
        mutex(services, 0, 0x3ff8, true, "invalid_scoped_mutex");
    }
    engine->write(0x3ff8, std::bit_cast<Word>(first));
    mutex(services, 0, 0x3ff8, true);
    mutex(services, worker, 0x3ff8, false);
    mutex(services, worker, 0x3ff8, true);
    mutex(services, worker, 0x3ff0, true);
    if (word(0x3ff8) != first || word(0x3ff0) != second) throw std::runtime_error("changed mutex slot");
    auto destroy = [&](std::string_view expected = {}) {
        try {
            services.destroy_mutex(engine->memory(), 0x3ff8);
        } catch (const std::runtime_error& e) {
            if (expected != e.what()) throw;
            return;
        }
        if (!expected.empty()) throw std::runtime_error("invalid destruction accepted");
    };
    mutex(services, 0, 0x3ff8, false);
    destroy("scoped_mutex_locked");
    mutex(services, 0, 0x3ff8, true);
    destroy();
    destroy();
    mutex(services, 0, 0x3ff8, false, "invalid_scoped_mutex");
    engine->write(0x3ff8, std::bit_cast<Word>(first));
    destroy("invalid_scoped_mutex");
    call("YaHc3GS7y7g", 0x3ff8, 2, 0, 0);
    mutex(services, 0, 0x3ff8, false);
    mutex(services, 0, 0x3ff8, true);
    if (word(0x3ff8) == first) throw std::runtime_error("recycled live mutex token");

    // A new session can reuse a slot and token without inheriting its owner or waiters.
    mutex(services, 0, 0x3ff8, false);
    mutex(services, worker, 0x3ff8, false, "scoped_lock_wait");
    call("YaHc3GS7y7g", 0x3ff8, 0x102, 0, 0, {}, &other);
    if (word(0x3ff8) != first) throw std::runtime_error("mutex restart mismatch");
    mutex(other, worker, 0x3ff8, false);
    mutex(other, worker, 0x3ff8, false);
    mutex(other, worker, 0x3ff8, true);
    mutex(other, worker, 0x3ff8, true);
    other.destroy_mutex(engine->memory(), 0x3ff8);
    call("tsvEmnenz48", 0, 1, 2, 0, "invalid_destructor");
    call("tsvEmnenz48", 0x1000, 1, 2, 0);
    call("1D0H2KNjshE", 0, 0, 0, 0, "unsupported_powf_arguments");
    call("1D0H2KNjshE", 0x40000000, 0x43000000, 0, 0, "unsupported_powf_result");
    call("1D0H2KNjshE", 0x40000000, 0x40400000, 0, 99);
}
