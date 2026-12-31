#include "scoped_entry.hpp"
#include "scoped_plugins.hpp"
#include "runtime/module_read.hpp"
#include "runtime/service_index.hpp"
#include "runtime/session.hpp"
#include "services/scoped_system_extra.hpp"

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
    ScopedPlugins plugins(*engine, *tree, plan, startup, objects, providers, index);

    // Both generated PRXs call this import in DT_INIT. The main image does not.
    constexpr auto frequency = std::ranges::find(adapters, services::counter_frequency_nid, &Adapter::nid)->trap;
    check(!index.find(frequency), "plugin service present before load");
    // The plugin fixture supplies both file names and an initially negative
    // argument that makes the first DT_INIT fail after calling the service.
    const auto base = plan.modules.front().bias;
    const auto log = base + 0x4100, guest = base + 0x4200, other = base + 0x42c0;
    // Enter at the callback stub's RET. Each completion leaves the guest
    // paused at that same RET, ready for the next loader request.
    const cpu::Registers frame{.rip = ScopedPlugins::finished + 1, .rsp = top - page - 8, .fs = scoped_fs};
    const auto thread = engine->create(frame);
    const auto caller = startup.entry.rip;
    check(services::scoped_io::put(engine->memory(), frame.rsp, caller), "plugin return slot");
    Session session(*engine, std::array{thread}, 1000, 100,
                    std::chrono::steady_clock::now() + std::chrono::seconds(5));
    unsigned calls{};
    auto request = [&](std::string_view nid, uint64_t argument) {
        auto r = frame;
        r.rdi = argument;
        r.rsi = 4;
        r.rdx = log;
        auto result = plugins.request(nid, thread, r, caller, top - scoped_stack_size, top, 0, true);
        while (!result) {
            const auto exit = session.waits.next(index).exit;
            check(exit.reason == cpu::Reason::service, "plugin callback dispatch");
            if (exit.trap_pc == frequency) {
                ++calls;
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
    check(load(guest) == 0x80020008 && calls == 1 && !index.find(frequency), "failed init left trap");
    check(services::scoped_io::put(engine->memory(), log, 0u), "clear init failure");
    const auto handle = load(guest);
    check(int32_t(handle) > 0 && calls == 2 && index.find(frequency), "missing plugin service");
    check(load(guest) == handle && !unload(handle) && index.find(frequency), "lost retained handle trap");
    const auto shared = load(other);
    check(int32_t(shared) > 0 && handle != shared && calls == 3, "second owner");
    check(!unload(handle) && index.find(frequency), "lost shared trap");
    check(!unload(shared) && !index.find(frequency), "final unload left trap");
    const auto reloaded = load(guest);
    check(int32_t(reloaded) > 0 && reloaded != handle && calls == 4 && index.find(frequency), "reload lost trap");
    check(!unload(reloaded) && !index.find(frequency), "reloaded trap leaked");
} catch (const std::runtime_error& error) {
    std::cerr << error.what() << '\n';
    return std::string_view(error.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
