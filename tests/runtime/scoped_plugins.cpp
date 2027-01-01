#include "scoped_entry.hpp"
#include "scoped_plugins.hpp"
#include "runtime/module_read.hpp"
#include "runtime/service_index.hpp"
#include "runtime/session.hpp"
#include "services/scoped_system_extra.hpp"
#include "services/scoped_cxx.hpp"

#include <iostream>

using namespace ps5;
using namespace ps5::runtime;
using namespace ps5::runtime::live_profile;

int main(int argc, char** argv) try {
    if (argc != 2) return 2;
    using scoped_detail::check;
    {
        std::array<loader::Mapping, 2> modules{};
        modules[0].name = "Media/Modules/One.prx";
        modules[1].name = "Media/Modules/one.prx";
        auto match = [&](std::string_view key) { return ScopedPlugins::resident_module(modules, key); };
        check(!match("Media/Modules/ONE.prx"), "ambiguous module alias");
        check(match(modules[1].name) == &modules[1], "exact startup spelling");
        modules[1].name = "Media/Modules/two.prx";
        check(match("Media/Modules/ONE.prx") == &modules[0], "unique startup spelling");
        check(!match("Media/Plugins/ONE.prx") && !match("Media/Modules/../Modules/One.prx") &&
              !match("One.prx"), "module path boundary");
    }
    const auto tree = content::open_directory(argv[1]);
    services::NativeObjects objects(read_entry_snapshot(*tree, "sce_module/libc.prx"), object_base);
    auto remaining = module_read_budget;
    const auto plan = loader::plan_typed("eboot.bin", [&](std::string_view name) {
        return read_planned_module(*tree, name, remaining);
    }, session_catalog(&objects));
    auto engine = cpu::unicorn();
    const auto startup = prepare_scoped_entry(*engine, plan, read_entry_snapshot(*tree, "eboot.bin"), objects);
    services::Random random;
    services::Counter counter;
    services::SystemStatus system;
    services::GameIntent intent;
    services::Heap heap;
    ServiceRegistry providers(random, counter, system, intent, heap, startup.targets);
    ServiceIndex index;
    for (const auto& [pc, binding] : startup.targets) index.insert({pc, pc + 1});
    services::ScopedCxx cxx(plan, uint64_t{});
    ScopedPlugins plugins(*engine, *tree, plan, startup, objects, providers, index, cxx);

    // Both generated PRXs call this import in DT_INIT. The main image does not.
    constexpr auto frequency = std::ranges::find(adapters, services::counter_frequency_nid, &Adapter::nid)->trap;
    check(!index.find(frequency), "plugin service present before load");
    // The plugin fixture supplies both file names and an initially negative
    // argument that makes the first DT_INIT fail after calling the service.
    const auto base = plan.modules.front().bias;
    const auto log = base + 0x4100, guest = base + 0x4200, other = base + 0x42c0;
    // Enter at the callback stub's RET. Each completion leaves the guest
    // paused at that same RET, ready for the next loader request.
    // At the loader trap RDX still holds the caller's data pointer.
    const cpu::Registers frame{.rip = ScopedPlugins::finished + 1, .rsp = top - page - 8,
                               .fs = scoped_fs, .rdx = log};
    const auto thread = engine->create(frame);
    const auto caller = startup.entry.rip;
    check(services::scoped_io::put(engine->memory(), frame.rsp, caller), "plugin return slot");
    Session session(*engine, std::array{thread}, 1000, 100,
                    std::chrono::steady_clock::now() + std::chrono::seconds(5));
    unsigned calls{};
    uint64_t previous{}, first{};
    auto reject = [&](uint64_t target, const loader::Mapping* owner, auto nid) {
        try {
            cxx.dispatch(nid, engine->memory(), {.rdi = target}, owner);
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) == "invalid_scoped_exit_callback") return;
            throw;
        }
        throw std::runtime_error("unchecked plugin callback");
    };
    auto request = [&](std::string_view nid, uint64_t argument) {
        auto r = frame;
        r.rdi = argument;
        r.rsi = 4;
        r.rdx = log;
        auto result = plugins.request(nid, thread, r, caller, top - scoped_stack_size, top, 0, true);
        while (!result) {
            const auto exit = session.waits.next(index).exit;
            if (exit.reason != cpu::Reason::service) throw std::runtime_error(exit.detail);
            if (exit.trap_pc == frequency) {
                check(exit.state.rdi == 4 && exit.state.rsi == log && !exit.state.rdx, "plugin start arguments");
                ++calls;
                // Simulate __cxa_atexit during this generated DT_INIT.
                uint64_t pc{};
                check(services::scoped_io::get(engine->memory(), exit.state.rsp, pc), "init return");
                auto* owner = plugins.executable(pc);
                check(owner && plugins.pending(thread) && plugins.loading(), "missing init owner");
                // Check the link actually pushed by the guest trampoline.
                auto tail = frame;
                tail.rsp -= 32;
                uint64_t link{};
                check(services::scoped_io::get(engine->memory(), tail.rsp, link) &&
                      plugins.caller(thread, tail, link) == owner &&
                      !plugins.caller(thread, tail, link - 2), "plugin tail link");
                const auto bias = owner->module().bias;
                const auto* image = &owner->module();
                reject(bias + 0x1100, nullptr, services::cxa_atexit_nid);
                reject(bias + 0x1100, image, services::atexit_nid);
                reject(bias + 0x2000, image, services::cxa_atexit_nid);
                reject(bias + 0x4000, image, services::cxa_atexit_nid);
                if (calls == 3) reject(first + 0x1100, image, services::cxa_atexit_nid);
                previous = bias;
                check(!cxx.dispatch(services::cxa_atexit_nid, engine->memory(),
                                    {.rdi = bias + 0x1100, .rsi = log, .rdx = bias + 0x4000}, image), "register exit");
                engine->set_rax(thread, services::Counter::frequency());
            } else {
                check(exit.trap_pc == ScopedPlugins::finished, "unexpected plugin exit");
                if (auto done = plugins.resume(thread, exit.state)) result = done->value;
            }
        }
        return *result;
    };
    auto load = [&](uint64_t path) { return request(services::load_start_nid, path); };
    auto unload = [&](uint32_t handle) { return request(services::stop_unload_nid, handle); };
    auto drain = [&](uint64_t bias) {
        const auto dso = bias + 0x4000;
        check(cxx.finalize_next(dso, [&](const auto& record) {
            check(record.callback == bias + 0x1100 && record.argument == log && record.dso == dso,
                  "wrong plugin registration");
        }), "missing plugin registration");
        check(!cxx.finalize_next(dso, [](const auto&) {}), "duplicate plugin registration");
    };
    check(load(guest) == 0x80020008 && calls == 1 && !index.find(frequency), "failed init left trap");
    check(!cxx.exit_count() && !plugins.executable(previous + 0x1100), "failed init left callback");
    first = previous;
    check(services::scoped_io::put(engine->memory(), log, 0u), "clear init failure");
    const auto handle = load(guest);
    check(int32_t(handle) > 0 && calls == 2 && index.find(frequency), "missing plugin service");
    check(load(guest) == handle && !unload(handle) && index.find(frequency), "lost retained handle trap");
    check(previous == first && cxx.exit_count() == 1, "lost retained registration");
    const auto shared = load(other);
    check(int32_t(shared) > 0 && handle != shared && calls == 3, "second owner");
    check(previous != first && cxx.exit_count() == 2, "missing independent registration");
    drain(first);
    check(!unload(handle) && index.find(frequency), "lost shared trap");
    check(!plugins.executable(first + 0x1100), "released plugin still mapped");
    drain(previous);
    check(!unload(shared) && !index.find(frequency), "final unload left trap");
    const auto reloaded = load(guest);
    check(int32_t(reloaded) > 0 && reloaded != handle && calls == 4 && index.find(frequency), "reload lost trap");
    check(previous == first && cxx.exit_count() == 1, "reused an old registration");
    drain(previous);
    check(!unload(reloaded) && !index.find(frequency), "reloaded trap leaked");
} catch (const std::runtime_error& error) {
    std::cerr << error.what() << '\n';
    return std::string_view(error.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
