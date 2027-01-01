#include "scoped_entry_fixture.hpp"
#include "scoped_entry.hpp"
#include "scoped_live.hpp"
#include "window.hpp"
#include "services/scoped_pad.hpp"
#include "services/scoped_map.hpp"
#include "session_heap.hpp"
#include "runtime/session.hpp"
#include "services/defaults.hpp"
#include "services/scoped_agc.hpp"
#include "services/init_env.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

void deadline_options() {
    using namespace std::chrono_literals;
    auto parse = [](std::vector<std::string> flags, uint64_t expected, std::chrono::seconds watchdog = 0s) {
        std::vector<char*> argv(3);
        for (auto& flag : flags) argv.push_back(flag.data());
        Checkpoints options;
        check(options.parse(static_cast<int>(argv.size()), argv.data()) == (expected != 0),
              "unexpected scoped deadline parse result");
        if (!expected) return;
        check(options.seconds == expected && !options.enabled() && options.flip_watchdog == 0s,
              "wrong scoped deadline");
        Checkpoints window;
        check(window.parse(static_cast<int>(argv.size()), argv.data(), true) &&
              window.seconds == (watchdog == 0s ? expected : 900) && window.flip_watchdog == watchdog,
              "wrong Automatic window deadline");
    };
    constexpr auto flag = "--scoped-seconds";
    parse({}, 360, 360s);
    parse({flag, "360"}, 360);
    parse({flag, "900"}, 900);
    parse({"--extended-mappings"}, 360, 360s);
    parse({"--large-mappings"}, 360, 360s);
    parse({"--guest-clock-divisor", "1"}, 360, 360s);
    parse({"--guest-clock-divisor", "2"}, 360);
    parse({"--validate-runtime"}, 360);
    parse({"--capture-submission", "packet"}, 360);
    parse({"--gpu-capture-dir", "output"}, 360);
    parse({"--stop-after-first-submission"}, 360);
    parse({"--capture-command-root", "packet"}, 360);
    parse({"--capture-command-root", "packet", "--capture-submission", "other"}, 0);
    parse({"--stop-after-first-submission", "--capture-command-root", "packet"}, 0);
    parse({"--capture-command-root", "packet", "--gpu-capture-dir", "dir"}, 0);
    parse({"--skip-draw-flips", "2"}, 360);
    parse({"--shader-library", "cache"}, 360, 360s);
    parse({"--shader-library", "cache", "--shader-requests", "new",
           "--shader-exporter", "tools", "--shader-store", "store"}, 360, 360s);
    parse({"--shader-requests", "new"}, 0);
    parse({"--shader-library", "cache", "--shader-exporter", "tools"}, 0);
    parse({"--shader-library", "cache", "--shader-library", "other"}, 0);
    parse({flag, "1", "--unicorn"}, 0);
    parse({"--native-arm64", "--large-mappings", flag, "1800"}, 1800);
    constexpr auto menu = "--menu-probe-flips";
    constexpr auto skip = "--skip-draw-flips";
    parse({skip, "181", "--validate-runtime", "--extended-mappings"}, 360);
    for (const auto* value : {"0", "1", "10001", "-1", "2x"}) parse({skip, value}, 0);
    parse({skip, "2", skip, "2"}, 0);
    parse({skip, "2", "--stop-after-first-submission"}, 0);
    for (const auto* other : {menu, "--shader-library", "--checkpoint-load", "--capture-submission"})
        parse({skip, "2", other, "1,2,3"}, 0);
    parse({menu, "1,2,3"}, 360);
    parse({flag, "5400", menu, "1,2,3"}, 5400);
    parse({menu, "1,2,3", flag, "1801"}, 1801);
    parse({menu, "1,2,3", flag, "5401"}, 0);
    parse({flag, "5400"}, 0);
    parse({flag, "1801", "--stop-after-first-submission"}, 0);
    parse({menu, "1,2,3", flag, "0"}, 0);
    parse({flag, "1", menu, "1,2,3", flag, "5400"}, 0);
    parse({flag, "360", flag, "5"}, 0);
    parse({flag}, 0);
    for (const char* bad : {"", "0", "01", "1801", "-3", "+3", " 3", "3 ", "3s", "1.5",
                            "0x10", "18446744073709551616", "--validate-runtime"})
        parse({flag, bad}, 0);
}

void menu_probe() {
    auto parse = [](std::vector<std::string> flags, bool valid) {
        std::vector<char*> argv(3);
        for (auto& flag : flags) argv.push_back(flag.data());
        Checkpoints options;
        check(options.parse(static_cast<int>(argv.size()), argv.data()) == valid, "menu probe options");
        if (valid) {
            check(options.menu.enabled() && options.headless_only(), "menu must be headless");
            if (options.enabled())
                check(options.load && options.native_launch_allowed(true, false) &&
                      !options.native_launch_allowed(true, true) && !options.native_launch_allowed(false, false),
                      "menu restore requires headless Automatic");
        }
        return options.menu;
    };
    constexpr auto flag = "--menu-probe-flips";
    for (auto bad : {"0,2,3", "01,2,3", "1,1,3", "1,3,2", "1,2", "1,,3", "1,2,3,", "1,2,3,4",
                     "1,2,+3", "1,2,18446744073709551616"})
        parse({flag, bad}, false);
    for (auto other : {flag, "--checkpoint-load", "--capture-submission", "--gpu-capture-dir"})
        parse({flag, "1,2,3", other, "1,2,3"}, false);
    parse({flag, "1,2,3", "--checkpoint-observe-from", "1"}, false);
    parse({flag, "1,2,3", "--checkpoint-save", "file", "--checkpoint-after-init"}, false);
    parse({flag, "1,2,3", "--stop-after-first-submission"}, false);

    constexpr auto buttons = "--menu-probe-buttons";
    constexpr auto actions = "cross,down,up";
    constexpr auto flips = "2,5,8,11";
    parse({buttons, actions, flag, flips}, true);
    parse({flag, flips, "--native-checkpoint", "--checkpoint-load", "state", buttons, actions}, true);
    parse({buttons, "up", flag, "1,2"}, true);
    parse({flag, "1,2,3", buttons, "down,up"}, true);
    parse({buttons, actions}, false);
    parse({flag, flips, buttons}, false);
    parse({buttons, actions, flag, flips, buttons, actions}, false);
    parse({flag, flips, buttons, actions, flag, flips}, false);
    parse({buttons, actions, flag, flips, "--capture-submission", "file"}, false);
    parse({flag, flips, buttons, actions, "--native-checkpoint", "--checkpoint-save", "file",
           "--checkpoint-after-init"}, false);
    for (auto bad : {"", "cross,down", "cross,,up", ",down,up", "cross,down,", "cross,down,up,",
                     "Cross,down,up", "cross, down,up", "cross,down,unknown", "cross,down,up,left"})
        parse({flag, flips, buttons, bad}, false);
    for (auto bad : {"2,5,8", "2,5,8,11,14", "2,5,8,8", "2,5,8,7", "2,5,8,011", "2,5,8,11,",
                     "2,5,8,18446744073709551616"})
        parse({buttons, actions, flag, bad}, false);
    parse({buttons, "up,right,down,left,circle,cross,up,up,up", flag, "1,2,3,4,5,6,7,8,9,10"}, false);
    auto longest = parse({flag, "1,2,3,4,5,6,7,8,9", buttons, "up,right,down,left,circle,cross,up,up"}, true);
    uint64_t target = 1;
    for (auto mask : {0x10u, 0x20u, 0x40u, 0x80u, 0x2000u, 0x4000u, 0x10u, 0x10u}) {
        check(longest.select(target++, [] {}) && longest.buttons() == mask, "wrong selected button");
        longest.delivered();
        check(!longest.buttons(), "missing selected release");
        longest.delivered();
    }
    check(!longest.complete() && longest.select(target, [] {}) && longest.complete() &&
          longest.deliveries == 16 && !longest.buttons(), "wrong final menu capture");

    const std::vector<std::string> load{"--native-checkpoint", "--checkpoint-load", "state"};
    auto both_orders = [&](std::vector<std::string> extra, bool valid) {
        auto flags = load;
        flags.insert(flags.end(), extra.begin(), extra.end());
        const std::vector<std::string> menu{flag, "6,7,8"};
        flags.insert(flags.end(), menu.begin(), menu.end());
        parse(flags, valid);
        std::rotate(flags.begin(), flags.end() - menu.size(), flags.end());
        parse(flags, valid);
    };
    both_orders({}, true);
    for (const auto& other : std::vector<std::vector<std::string>>{
            {"--checkpoint-save", "next", "--checkpoint-after-init"}, {"--checkpoint-observe-from", "1"},
            {"--capture-submission", "file"}, {"--gpu-capture-dir", "dir"}, {"--stop-after-first-submission"},
            {"--skip-draw-flips", "2"}, {"--capture-next-submission", "file", "--step-events", "1"},
            {"--native-arm64"}, {"--extended-mappings"}, {"--large-mappings"}, {"--shader-library", "dir"},
            {"--guest-clock-divisor", "2"}, {"--stop-after-checkpoint"}, {flag, "7,8,9"}})
        both_orders(other, false);
    for (auto schedule : {"4,6,7", "5,6,7"}) {
        auto stale = parse({flag, schedule, "--native-checkpoint", "--checkpoint-load", "state"}, true);
        services::ScopedPad pad;
        try {
            stale.start(pad, 5);
            throw std::logic_error("accepted passed milestone");
        } catch (const std::runtime_error& error) {
            check(std::string_view(error.what()) == "menu_probe_target_passed" && !stale.buttons() &&
                  !stale.fresh_surfaces && !stale.deliveries, "wrong passed milestone failure");
        }
    }

    auto probe = parse({flag, "2,5,8", "--shader-library", "library", "--validate-runtime", "--extended-mappings"}, true);
    auto reject = [](MenuProbe copy, uint64_t id, std::string_view reason) {
        try { copy.select(id, [] {}); }
        catch (const std::runtime_error& e) { check(e.what() == reason, "wrong menu probe failure"); return; }
        throw std::runtime_error("missing menu probe failure");
    };
    probe.delivered();
    check(!probe.select(1, [] {}) && !probe.buttons() && !probe.deliveries, "input before menu");
    reject(probe, 3, "menu_probe_missing_surface");
    auto collision = probe;
    try {
        collision.select(2, [] { throw std::runtime_error("capture_create_failed"); });
        throw std::logic_error("ignored readback collision");
    } catch (const std::runtime_error& error) {
        check(std::string_view(error.what()) == "capture_create_failed" && !collision.captures &&
              !collision.buttons(), "collision armed menu input");
    }
    for (auto [id, button] : {std::pair{2u, 0x40u}, std::pair{5u, 0x4000u}}) {
        check(probe.select(id, [] {}) && probe.buttons() == button, "missing press");
        reject(probe, id + 3, "menu_probe_missing_input");
        probe.delivered();
        check(!probe.buttons(), "missing release");
        reject(probe, id + 3, "menu_probe_missing_input");
        probe.delivered();
        probe.delivered();
        check(!probe.buttons() && !probe.select(id + 1, [] {}) && !probe.complete(), "early input");
    }
    check(probe.select(8, [] {}) && probe.complete() && probe.deliveries == 4, "incomplete menu probe");
}

void guest_clock_options() {
    auto parse = [](std::vector<std::string> flags, unsigned expected) {
        std::vector<char*> argv(3);
        for (auto& flag : flags) argv.push_back(flag.data());
        Checkpoints options;
        check(options.parse(static_cast<int>(argv.size()), argv.data()) == (expected != 0),
              "unexpected guest clock parse result");
        if (expected) check(options.guest_clock_divisor == expected, "wrong clock divisor");
    };
    constexpr auto flag = "--guest-clock-divisor";
    parse({}, 1);
    parse({flag, "1", "--native-checkpoint", "--checkpoint-load", "state"}, 1);
    parse({"--native-arm64", flag, "32", "--large-mappings", "--scoped-seconds", "2"}, 32);
    parse({flag, "4", "--unicorn"}, 0);
    parse({flag}, 0);
    parse({flag, "1", flag, "2"}, 0);
    parse({flag, "2", "--native-checkpoint", "--checkpoint-save", "state", "--checkpoint-after-init"}, 0);
    parse({"--native-checkpoint", "--checkpoint-load", "state", flag, "2"}, 0);
    parse({flag, "2", "--checkpoint-observe-from", "1"}, 0);
    for (const char* bad : {"", "0", "01", "33", "-1", "+2", " 3", "3 ", "3.0", "18446744073709551616"})
        parse({flag, bad}, 0);
}

void resumed_window_input() {
    auto parse = [](std::vector<std::string> flags) {
        std::vector<char*> argv(3);
        for (auto& flag : flags) argv.push_back(flag.data());
        Checkpoints options;
        check(options.parse(static_cast<int>(argv.size()), argv.data(), true), "invalid checkpoint fixture");
        if (options.enabled()) check(!options.flip_watchdog.count(), "checkpoint renewed window deadline");
        check(!options.interactive_resume(false),"headless controller");
        if (options.native_checkpoint) {
            check(!options.native_launch_allowed(false,true) && options.native_launch_allowed(true,false),
                  "native automatic mode");
            return options.native_launch_allowed(true,true);
        }
        return options.interactive_resume(true);
    };
    constexpr auto load = "--checkpoint-load";
    check(!parse({}), "unexpected interactive continuation");
    constexpr auto native = "--native-checkpoint";
    check(parse({native,load,"state","--validate-runtime"}) &&
          !parse({native,"--checkpoint-save","next","--checkpoint-after-init"}) &&
          !parse({native,load,"state","--checkpoint-save","next","--checkpoint-after-calls","2"}) &&
          !parse({native,load,"state","--checkpoint-observe-from","1"}) &&
          !parse({native,load,"state","--gpu-capture-dir","directory"}),
          "native window requires load-only");

    struct TestWindow final : Window {
        void present(DisplayFrame,uint32_t,uint64_t,uint64_t,std::optional<uint64_t>) override {}
    } window;
    auto engine = cpu::unicorn();
    constexpr uint64_t buffer = 0x10000;
    engine->map(buffer,16384,6);
    auto& memory = engine->memory();
    services::ScopedPad original;
    check(!original.dispatch(services::pad_init_nid,memory,{}) &&
          original.dispatch(services::pad_open_nid,memory,{.rdi=services::ScopedUser::initial_user})==1,
          "open checkpoint controller");
    char path[] = "pad-state-XXXXXX";
    const int fd = mkstemp(path);
    check(fd>=0 && !close(fd) && !unlink(path),"temporary pad checkpoint");
    const checkpoint::Digest identity{1};
    checkpoint::Archive(true,[]{}).save(path,identity,[&](auto& ar){ar(original);});
    window.pad->publish(window_pad_input(0x4000),false);
    window.pad->publish(window_pad_input(0x40),false);
    services::ScopedPad restored;
    auto restore = [&](checkpoint::Digest expected) {
        checkpoint::Archive(true,[]{}).load(path,expected,[&](auto& ar){ar(restored);});
    };
    try {
        restore({});
        throw std::logic_error("accepted mismatched controller archive");
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what())=="checkpoint_incompatible" && !restored.initialized(),
              "decoded controller before identity validation");
    }
    restore(identity);
    check(!unlink(path) && restored.known_handle(1),"restore controller");
    auto sample = [&](bool state, uint32_t expected, uint8_t y, bool interactive) {
        const auto nid = state ? services::scoped_pad_nids[1] : services::pad_read_nid;
        check(restored.dispatch(nid,memory,{.rdi=1,.rsi=buffer,.rdx=1})==(state ? 0u : 1u),
              "controller read");
        std::array<uint8_t,120> data{};
        engine->read(buffer,data);
        uint32_t buttons{};
        uint64_t timestamp{};
        std::memcpy(&buttons,data.data(),4);
        std::memcpy(&timestamp,data.data()+80,8);
        check(buttons==expected && data[4]==128 && data[5]==y && data[76]==1 &&
              (timestamp!=0)==interactive,"wrong restored controller sample");
    };
    sample(false,0,128,false);
    try {
        restored.bind(window.resume_pad_source());
        throw std::logic_error("accepted a missing input reset");
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what())=="window_pad_reset_failed","wrong reset error");
    }
    sample(true,0,128,false);
    window.reset_pad = [&] { window.pad->publish({},true); return true; };
    restored.bind(window.resume_pad_source());
    sample(true,0,128,true);
    // A complete tap between two polls still reaches both read ABIs in order.
    window.pad->publish(window_pad_input(0x10),false);
    window.pad->publish({},false);
    sample(false,0x10,0,true);
    sample(true,0,128,true);
    try {
        checkpoint::Archive{}.save(path,{},[&](auto& ar){ar(restored);});
        throw std::logic_error("saved external controller");
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what())=="checkpoint_external_pad","wrong external controller error");
    }
}

void heap_checkpoints() {
    using services::Heap;
    checkpoint::Hash hash;
    hash.string("fixture");
    const auto legacy = session_heap(false, hash);
    const auto expanded = session_heap(true, hash);
    auto original = hash;
    check(legacy.arenas == StartupHeap::extended && legacy.identity == original.finish() &&
          expanded.arenas == StartupHeap::expanded && expanded.identity != legacy.identity,
          "heap checkpoint identity");
    for (auto layout : {legacy, expanded}) {
        char path[] = "heap-state-XXXXXX";
        const int fd = mkstemp(path);
        check(fd >= 0 && !close(fd) && !unlink(path), "temporary checkpoint");
        Heap heap;
        const auto bytes = secondary_bytes(layout.arenas);
        heap.enable_secondary_arena(bytes);
        check(heap.malloc(Heap::capacity) == Heap::base &&
              heap.malloc(bytes - 16) == Heap::secondary_base, "checkpoint allocation");
        auto engine = cpu::unicorn();
        map_startup_heap(*engine, layout.arenas);
        engine->create({});
        const std::array<uint8_t, 4> marker{1, 2, 3, 4};
        const auto at = Heap::secondary_base + (bytes == Heap::secondary_capacity
            ? bytes - 32 : Heap::secondary_capacity - 2);
        check(engine->memory().write(at, marker) == cpu::CopyResult::ok, "checkpoint marker");
        checkpoint::Archive(true).save(path, layout.identity, [&](auto& ar) {
            engine->checkpoint_state(ar);
            ar(heap);
        });
        engine.reset();
        const auto selected = session_heap(layout.arenas == StartupHeap::expanded, hash);
        check(selected.identity == layout.identity && selected.arenas == layout.arenas,
              "extended resume changed heap profile");
        Heap restored;
        restored.enable_secondary_arena(secondary_bytes(selected.arenas));
        engine = cpu::unicorn();
        map_startup_heap(*engine, selected.arenas);
        checkpoint::Archive(true).load(path, selected.identity, [&](auto& ar) {
            engine->checkpoint_state(ar);
            ar(restored);
        });
        std::array<uint8_t, 4> result{};
        check(restored.contains(at, result.size()) &&
              engine->memory().read(at, result) == cpu::CopyResult::ok && result == marker,
              "restored heap bytes");
        check(restored.malloc(16) == Heap::secondary_base + bytes - 16 && !restored.malloc(1),
              "restored heap boundary");
        restored.free(Heap::secondary_base);
        check(restored.malloc(bytes - 16) == Heap::secondary_base, "restored heap request limit");
        if (layout.arenas == StartupHeap::expanded) {
            try {
                checkpoint::Archive{}.load(path, session_heap(false, hash).identity,
                                           [](auto&) { throw std::logic_error("wrong heap restored"); });
                throw std::logic_error("expanded checkpoint accepted without extended mappings");
            } catch (const std::runtime_error& error) {
                check(std::string_view(error.what()) == "checkpoint_incompatible", "wrong profile error");
            }
        }
        check(!unlink(path), "remove temporary checkpoint");
    }
}

void mapping_options() {
    auto parse = [](std::vector<std::string> flags, bool valid) {
        std::vector<char*> argv(3);
        for (auto& flag : flags) argv.push_back(flag.data());
        Checkpoints options;
        check(options.parse(static_cast<int>(argv.size()), argv.data()) == valid,
              "unexpected extended mappings parse result");
        return std::pair{options.extended_mappings, options.enabled()};
    };
    constexpr auto flag = "--extended-mappings";
    check(parse({}, true) == std::pair{false, false}, "extended mappings enabled by default");
    check(parse({flag}, true) == std::pair{true, false}, "mapping option enabled checkpoints");
    parse({"--checkpoint-load", "previous"}, false);
    parse({"--checkpoint-save", "next", "--checkpoint-after-init"}, false);
    parse({"--native-checkpoint", "--checkpoint-load", "previous", flag}, false);
    parse({"--native-checkpoint", "--checkpoint-save", "next", "--checkpoint-after-init"}, true);
    constexpr auto stop = "--stop-after-checkpoint";
    parse({"--native-checkpoint", "--checkpoint-save", "next", "--checkpoint-after-calls", "5", stop}, true);
    parse({stop}, false);
    parse({"--native-checkpoint", "--checkpoint-load", "previous", stop}, false);
    parse({"--native-checkpoint", "--checkpoint-save", "next", "--checkpoint-after-init", stop, stop}, false);
    parse({"--native-checkpoint", "--checkpoint-save", "next", "--checkpoint-after-init",
           "--checkpoint-observe-from", "1", stop}, false);
    parse({"--native-checkpoint", "--checkpoint-load", "previous", "--checkpoint-save", "next",
           "--checkpoint-after-submission", "7"}, true);
    for (auto trigger : {"--checkpoint-on-varied-flip", "--checkpoint-before-failure"})
        parse({"--native-checkpoint", "--checkpoint-save", "next", trigger}, false);
    for (auto trigger : {"--checkpoint-before-event", "--checkpoint-before-import"})
        parse({"--native-checkpoint", "--checkpoint-save", "next", trigger, "12345678901"}, false);
    parse({flag, flag}, false);
    parse({flag, "1"}, false);
}

void scoped_flip_interval() {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    constexpr uint64_t pc = 0x100000;
    auto engine = cpu::unicorn();
    engine->map(pc, 4096, 1);
    engine->write(pc, std::array<uint8_t, 3>{0xcc, 0xcc, 0xcc});
    const auto thread = engine->create({.rip = pc});
    const std::array<runtime::Trap, 3> traps{{{pc, pc + 1}, {pc + 1, pc + 2}, {pc + 2, pc + 3}}};
    Checkpoints window;
    std::array<char*, 3> argv{};
    check(window.parse(3, argv.data(), true), "Automatic window defaults rejected");
    const auto deadline = Clock::now() + std::chrono::seconds(window.seconds);
    runtime::Session session(*engine, std::array{thread}, 8, 1, deadline);
    auto next = [&](uint64_t expected) {
        const auto event = session.dispatch(traps);
        check(event.exit.reason == cpu::Reason::service && event.exit.trap_pc == expected &&
              session.ticks() == 1, "wrong scoped flip interval progress");
    };
    next(pc);
    session.begin_scoped_flip_interval();
    check(!session.ticks() && session.current_deadline() == deadline, "flip changed deadline or retained ticks");
    // The first renewal must shorten the startup allowance, even on an early flip.
    for (auto duration : {window.flip_watchdog, 60s, 360s}) {
        const auto before = Clock::now();
        session.begin_scoped_flip_interval(duration);
        const auto renewed = session.current_deadline();
        check(renewed < deadline, "window retained its startup allowance after a flip");
        check(renewed >= before + duration && renewed <= Clock::now() + duration,
              "window watchdog did not restart at the flip");
    }
    next(pc + 1);
    const auto stop = session.dispatch(traps);
    check(stop.exit.reason == cpu::Reason::cancelled && stop.exit.detail == "dispatch_limit" &&
          stop.exit.state.rip == pc + 2 && session.ticks() == 1, "unrenewed flip interval exceeded budget");

    for (bool cancelled : {false, true}) {
        const auto limit = Clock::now() + (cancelled ? 60s : -1s);
        std::atomic_bool interrupted{cancelled};
        runtime::Session ended(*engine, std::array{thread}, 8, 1, limit);
        ended.bind_cancellation(interrupted);
        ended.begin_scoped_flip_interval(360s);
        check(ended.current_deadline() == limit, "flip revived an expired or cancelled session");
    }
}

using scoped_fixture::Elf;

services::NativeObjects backing() {
    const auto lib = scoped_fixture::libc_image();
    return {lib.bytes, object_base};
}

constexpr uint64_t bias = 0x800000, data = 0x4000, entry = 0x1100, hle = traps + 3 * page;

struct Application {
    Elf elf{0xfe10};
    loader::Plan plan;
    uint64_t init_return{}, next_return{};
    Application(const services::NativeObjects& objects, std::string_view defaults_nid = {},
                bool alternate = false, bool indirect = false, bool padded = false,
                uint64_t load_bias = bias) {
        using namespace loader;
        // Vary the ELF entry independently of the mapping bias. The alternate
        // stub calls backwards to both the PLT and DT_INIT.
        const uint64_t entry_pc = alternate ? 0x1800 : entry;
        elf.put(24, entry_pc);
        elf.segment(1, 1, 0x1000, 4096, 4096);
        elf.segment(1, 6, data, 256, 0x1080);
        elf.segment(1, 0, 0x5080, 128, 128);
        elf.segment(7, 4, data, 8, 13);
        auto emit = [&](unsigned offset, std::initializer_list<uint8_t> code) {
            std::copy(code.begin(), code.end(), elf.bytes.begin() + entry_pc + offset);
        };
        if (alternate)
            emit(0, {0x55, 0x48, 0x8b, 0xec, 0x41, 0x57, 0x41, 0x56, 0x53, 0x50,
                     0x44, 0x8b, 0x37, 0x48, 0x8b, 0xde, 0x4c, 0x8d, 0xbf, 8, 0, 0, 0});
        else
            emit(0, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x50,
                     0x44, 0x8b, 0x37, 0x48, 0x89, 0xf3, 0x4c, 0x8d, 0x7f, 8});
        unsigned first = alternate ? 23 : 20;
        if (padded) emit(first++, {0x90});
        const auto resume = first + (indirect ? 6 : 5);
        init_return = load_bias + entry_pc + resume;
        next_return = init_return + 8;
        auto call = [&](unsigned offset, int target) {
            emit(offset, {0xe8});
            elf.put(entry_pc + offset + 1, int32_t(target - int(entry_pc + offset + 5)));
        };
        if (indirect) {
            emit(first, {0xff, 0x15});
            elf.put(entry_pc + first + 2, int32_t(data + 16 - entry_pc - resume));
        } else call(first, 0x1300);
        if (alternate) {
            emit(resume, {0x48, 0x8b, 0xfb});
            emit(resume + 8, {0x48, 0x8d, 0x3d});
        } else {
            emit(resume, {0x48, 0x89, 0xdf});
            emit(resume + 8, {0x48, 0x8b, 0x3d});
        }
        call(resume + 3, 0x1310);
        call(resume + 15, 0x1310);
        call(resume + 20, 0x1200);
        // Each PLT entry jumps through its own relocated slot. Neither the
        // service PC nor the deferred stop address is embedded in guest text.
        auto plt = [&](int pc, int slot) {
            elf.bytes[pc] = 0xff;
            elf.bytes[pc + 1] = 0x25;
            elf.put(pc + 2, int32_t(slot - pc - 6));
        };
        plt(0x1300, data + 16);
        plt(0x1310, data + 32);

        auto& image = plan.modules.emplace_back();
        image.name = "generated";
        image.bias = load_bias;
        plan.initialization = {image.name};
        plan.stateless_dependencies.insert("libc.prx");
        auto& m = image.module;
        m = inspect(elf.bytes);
        m.init = 0x1200;
        m.compact_relative = true;
        m.relative = {{data, 0x1300}, {0x5078, 0x1200}};
        m.relocation_counts[8] = 2;
        m.symbols.emplace_back();
        auto bind = [&](std::string nid, uint64_t pc, SymbolKind kind, int64_t addend = 0,
                        bool agc = false) {
            auto& b = plan.bindings.emplace_back();
            b.module = image.name;
            b.symbol = nid + (agc ? "#C#D" : "#a#B");
            b.symbol_index = uint32_t(m.symbols.size());
            b.offset = data + b.symbol_index * 8;
            b.target = load_bias + b.offset;
            b.addend = addend;
            b.type = agc || !pc || nid == "bzQExy189ZI" ? 7 : 1;
            b.required = {agc ? "libSceAgc.prx" : "libc.prx", 0x209, "257/1", kind, b.symbol};
            b.deferred = !pc;
            if (pc) b.selected = Provider{b.required, ProviderSource::runtime, pc};
            b.decision = pc ? BindingDecision::bound : BindingDecision::deferred;
            b.value = pc + addend;
            m.symbols.push_back({b.symbol, 0, 0, 0, uint8_t(kind == SymbolKind::function ? 0x12 : 0x11), 0});
            m.relocations.push_back({b.offset, addend, b.type, b.symbol_index, b.type == 7});
        };
        const auto vt = std::ranges::find(objects.exports(), "byV+FWlAnB4", &NativeExport::nid);
        bind(vt->nid, vt->address, SymbolKind::data, 16);
        const auto catalog = provider_catalog(session_providers(&objects));
        const auto libc = std::ranges::find(catalog.native_dependencies, "libc.prx", &NativeDependency::dependency);
        for (auto nid : {"bzQExy189ZI", "Qazy8LmXTvw"}) {
            const auto offer = std::ranges::find(libc->exports, nid, &NativeExport::nid);
            check(offer != libc->exports.end(), "missing fixture provider");
            bind(nid, offer->address, SymbolKind::function);
        }
        bind("BBBBBBBBBBB", 0, SymbolKind::function);
        const auto fallback = std::ranges::find(libc->exports, "8u8lPzUEq+U", &NativeExport::nid);
        check(fallback != libc->exports.end(), "missing memchr");
        bind(fallback->nid, fallback->address, SymbolKind::function);
        const auto stop = std::ranges::find(scoped_calls, true, &ScopedCall::terminal);
        bind(std::string(stop->nid), stop->pc, SymbolKind::function);
        if (!defaults_nid.empty()) {
            const auto agc = std::ranges::find(catalog.native_dependencies, "libSceAgc.prx",
                                               &NativeDependency::dependency);
            check(agc != catalog.native_dependencies.end(), "missing AGC dependency");
            const auto offer = std::ranges::find(agc->exports, defaults_nid, &NativeExport::nid);
            check(offer != agc->exports.end(), "missing AGC defaults provider");
            plan.stateless_dependencies.insert(agc->dependency);
            bind(offer->nid, offer->address, SymbolKind::function, 0, true);
        }
    }
};

void scoped_defaults() {
    using services::ScopedAgc;
    using services::Defaults;
    using Result = cpu::CopyResult;
    auto guest = cpu::unicorn();
    auto& memory = guest->memory();
    ScopedAgc::map(*guest);
    ScopedAgc agc;
    constexpr uint64_t state = 0x300000 + page - 32, mode = 0x310000;
    guest->map(0x300000, page, 4);
    guest->map(mode, page, 6);
    std::array<uint8_t, 32> opaque;
    opaque.fill(0xa5);
    guest->write(state, opaque);
    auto read = [&]<class T = uint64_t>(uint64_t addr, T = {}) {
        std::array<uint8_t, sizeof(T)> bytes{};
        check(memory.read(addr, bytes) == Result::ok, "AGC defaults unreadable");
        return std::bit_cast<T>(bytes);
    };
    auto rejects = [](std::string_view reason, auto operation) {
        try { operation(); }
        catch (const std::runtime_error& error) {
            if (error.what() == reason) return;
            throw;
        }
        throw std::runtime_error("invalid AGC setup accepted");
    };
    rejects("agc_not_initialized", [&] { agc.trinity(memory, mode); });
    rejects("unsupported_agc_version", [&] { agc.initialize(memory, 0, 8); });
    rejects("unsupported_agc_version", [&] { agc.get(*guest, 8, false); });
    rejects("invalid_agc_setup", [&] { agc.get(*guest, 7, false); });
    // Commands.cpp:1346-55 verifies that the legacy entry ignores its first argument.
    for (auto ignored : std::array<uint64_t, 4>{0, 1, state + 1, UINT64_MAX}) {
        ScopedAgc fresh;
        check(!fresh.initialize(memory, ignored, 7) &&
              fresh.get(*guest, 7, false) == ScopedAgc::public_base, "AGC v7 inspected ignored argument");
    }
    rejects("invalid_agc_setup", [&] { agc.get(*guest, 7, true); });
    check(!agc.initialize(memory, state, 0x100000007ULL) &&
          agc.get(*guest, 0x100000007ULL, false) == ScopedAgc::public_base &&
          !agc.initialize(memory, state, 7) &&
          read(state, opaque) == opaque, "AGC v7 changed opaque state");
    guest->write(mode, std::array<uint8_t, 2>{1, 0x55});
    check(!agc.trinity(memory, mode) && read(mode, uint16_t{}) == 0x5500, "AGC v7 Trinity output");
    rejects("invalid_agc_setup", [&] { agc.get(*guest, 13, true); });
    // Commands.cpp:1346-55 also exercises the legacy v13 entry with
    // 0x12345678 in an ignored word. It must not depend on guest readability.
    constexpr auto last_word = state + 28;
    guest->write(last_word, std::bit_cast<std::array<uint8_t, 4>>(uint32_t{0x12345678}));
    for (auto ignored : std::array<uint64_t, 6>{0, 1, state, last_word, last_word + 1, UINT64_MAX}) {
        ScopedAgc fresh;
        rejects("unsupported_agc_version", [&] { fresh.initialize(memory, ignored, 0x10000000dULL); });
        check(!fresh.initialized(), "rejected version initialized AGC");
        check(!fresh.initialize(memory, ignored, 13) && fresh.initialized() &&
              fresh.get(*guest, 13, false) == Defaults::public_base &&
              fresh.get(*guest, 13, true) == Defaults::internal_base,
              "AGC v13 inspected ignored argument");
        rejects("invalid_agc_setup", [&] { fresh.get(*guest, 7, false); });
    }
    check(read(last_word, uint32_t{}) == 0x12345678, "AGC v13 mutated ignored word");
    rejects("invalid_agc_setup", [&] { agc.get(*guest, 13, false); });

    // Independent samples from AnyPS5 7251c7a8 Command/include/RegisterDefaultsData.hpp.
    // For each populated bank check its last slot, compact record and final pair.
    using Pair = std::array<uint32_t, 2>;
    using Record = std::array<uint32_t, 3>;
    struct Bank {
        uint32_t count, slots, last_offset;
        Record last_type;
        Pair first, last;
    };
    constexpr Bank external[] = {
        {489, 78, 487, {0x078d7060, 0x40934, 0}, {0x202, 0x00cc0010}, {0x82, 0x40004000}},
        {159, 29, 127, {0xbdf02a4c, 0x800471, 0}, {0x212, 0}, {0x2b, 0}},
        {55, 20, 52, {0x036ac8a6, 0xc044e, 0}, {0x41f, 0}, {0x25e, 0}},
        {}
    };
    constexpr Bank local[] = {
        {4, 4, 3, {0xf58fea31, 0x4040c, 0}, {0xe, 2}, {0x1b5, 1}},
        {15, 15, 14, {0xd9e6d9f7, 0x40439, 0}, {0x216, UINT32_MAX}, {1, 3}},
        {},
        {6, 3, 3, {0x929fd95d, 0x40c0b, 0}, {0x26c, 0}, {0x262, 0}}
    };
    std::array<uint8_t, 1> byte{};
    auto readonly = [&](uint64_t address) {
        check(memory.write(address, byte) == Result::protected_access, "writable AGC v7 data");
    };
    for (bool internal : {false, true}) {
        const auto base = agc.get(*guest, 7, internal);
        check(base == (internal ? 0x51600000 : 0x51400000) && read(base + 48) == base + 64 &&
              read(base + 56) == (internal ? 22u : 127u), "AGC v7 descriptor");
        readonly(base);
        readonly(base + 64);
        for (size_t offset = 0x4000; offset < 0x8000; offset += page)
            check(memory.read(base + offset, byte) == Result::unmapped, "AGC v7 descriptor guard");
        size_t index = 0;
        for (size_t i = 0; i < 4; ++i) {
            const auto& bank = internal ? local[i] : external[i];
            const auto table = read(base + i * 8);
            check(read(base + 32 + 4 * i, uint32_t{}) == bank.count, "AGC v7 bank count");
            if (!bank.slots) {
                check(!table, "AGC v7 empty bank");
                continue;
            }
            const auto end = base + (3 + 2 * i) * 0x4000;
            const auto first = end - 8 * bank.count;
            check(table == base + 4096 + index * 8 && read(table) == first &&
                  read(table + 8 * (bank.slots - 1)) == first + 8 * bank.last_offset,
                  "AGC v7 slot offsets");
            index += bank.slots;
            check(read(base + 64 + 12 * (index - 1), Record{}) == bank.last_type &&
                  read(first, Pair{}) == bank.first && read(end - 8, Pair{}) == bank.last,
                  "AGC v7 compact record or register pair");
            readonly(table);
            readonly(first);
            readonly(end - 1);
            for (size_t j = 0; j < 0x4000; j += page)
                check(memory.read(end + j, byte) == Result::unmapped, "AGC v7 missing guard");
        }
        check(agc.get(*guest, 7, internal) == base, "AGC v7 unstable address");
    }
    guest->write(state, std::array<uint8_t, 32>{0, 0, 0, 0, 1});
    rejects("unsupported_agc_version", [&] { agc.initialize(memory, state, 0x10000000dULL); });
    rejects("unsupported_agc_version", [&] { agc.get(*guest, 0x10000000dULL, false); });
    check(!agc.initialize(memory, state, 13) &&
          agc.get(*guest, 13, false) == Defaults::public_base &&
          agc.get(*guest, 13, true) == Defaults::internal_base, "AGC v13 compatibility");
    // Loader writes bypass guest permissions. Revalidate all exposed storage on lookup.
    const auto base = ScopedAgc::public_base;
    for (auto address : {base + 56, base + 64, base + 4096, base + 0xc000 - 8}) {
        const auto saved = read(address, uint8_t{});
        guest->write(address, std::array<uint8_t, 1>{uint8_t(saved ^ 1)});
        rejects("invalid_agc_defaults", [&] { agc.get(*guest, 7, false); });
        check(agc.get(*guest, 7, true) == ScopedAgc::internal_base &&
              agc.get(*guest, 13, false) == Defaults::public_base, "AGC defaults share backing");
        guest->write(address, std::array<uint8_t, 1>{saved});
        check(agc.get(*guest, 7, false) == base, "AGC defaults restoration");
    }
    check(!guest->began_execution(), "AGC defaults executed guest code");
    auto collision = cpu::unicorn();
    collision->map(ScopedAgc::public_base + 0xf000, page, 4);
    rejects("agc_defaults_guard_collision", [&] { ScopedAgc::map(*collision); });
}

auto registers(const cpu::Registers& r) {
    return std::array{r.rip, r.rsp, r.fs, r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp};
}

auto prepare_application(cpu::Engine& engine, const Application& app, const services::NativeObjects& objects) {
    auto startup = prepare_scoped_entry(engine, app.plan, app.elf.bytes, objects);
    auto read = [&]<class T = uint64_t>(uint64_t addr, T = {}) {
        std::array<uint8_t, sizeof(T)> bytes;
        engine.read(addr, bytes);
        return std::bit_cast<T>(bytes);
    };
    const auto& r = startup.entry;
    const auto& image = app.plan.modules.front();
    check(r.rip == image.bias + image.module.entry && r.rsp % 16 == 8 && r.rdi == r.rsp + 8 && r.rsi == callbacks + 1 &&
          read(r.rsp) == callbacks && read(r.rdi) == 1 && !read(r.rdi + 16), "wrong entry ABI");
    const auto arg = read(r.rdi + 8);
    check(startup.argument_record == std::vector<uint64_t>{1, arg, 0} &&
          read(arg, std::array<char, 10>{}) == std::to_array("generated"), "wrong argument record");
    check(read(r.fs) == r.fs && read(r.fs - 16) == image.bias + 0x1300 && !read(r.fs - 8), "wrong TLS");
    check(read(image.bias + 0x5078) == image.bias + 0x1200 && read(image.bias + data + 8) == app.plan.bindings[0].value,
          "missing tail or object relocation");
    return startup;
}

auto run_entry(cpu::Engine& engine, const Application& app, const runtime::PreparedStartup& startup) {
    auto& mem = engine.memory();
    auto read = [&](uint64_t address) {
        std::array<uint8_t, 8> bytes;
        engine.read(address, bytes);
        return std::bit_cast<uint64_t>(bytes);
    };
    const auto& r = startup.entry;
    const auto& init = app.plan.bindings[1];
    const auto& deferred = app.plan.bindings[3];
    const auto lazy = read(deferred.target);
    check(startup.init_env && startup.init_env->trap_pc == init.value &&
          startup.init_env->return_pc == app.init_return, "wrong verified CRT call");
    check(startup.targets.at(init.value) == &init && init.symbol.starts_with("bzQExy189ZI#") &&
          startup.targets.at(lazy) == &deferred && deferred.deferred, "wrong PLT identities");
    const std::array<runtime::Trap, 2> allowed{{{init.value, init.value + 1}, {lazy, lazy + 1}}};
    const auto thread = engine.create(r);
    runtime::Session session(engine, std::array{thread}, 8, 32,
                             std::chrono::steady_clock::now() + std::chrono::seconds(2));
    const auto before = session.dispatch(allowed);
    const auto& frame = before.exit.state;
    check(before.thread == thread && before.exit.reason == cpu::Reason::service &&
          before.exit.trap_pc == init.value && frame.rip == init.value + 1 &&
          frame.rsp == r.rsp - 48 && frame.fs == r.fs && frame.rdi == r.rdi && frame.rsi == r.rsi &&
          services::init_env(mem, frame, init.target, startup.init_env->return_pc), "wrong init_env boundary");

    // Simulate only the handler result. The engine must execute the actual
    // RET, then the guest must forward the saved exit callback to the next PLT.
    constexpr uint64_t result = 0x1234;
    engine.set_rax(thread, result);
    const auto resumed = session.dispatch({}, startup.init_env->return_pc);
    check(resumed.thread == thread && resumed.exit.reason == cpu::Reason::stopped &&
          resumed.exit.state.rip == startup.init_env->return_pc && resumed.exit.state.rsp == frame.rsp + 8 &&
          resumed.exit.state.rax == result && resumed.exit.state.fs == r.fs, "guest RET failed");
    const auto stop = session.dispatch(allowed);
    check(stop.thread == thread && stop.exit.reason == cpu::Reason::service &&
          stop.exit.trap_pc == lazy && stop.exit.state.rip == lazy + 1 &&
          stop.exit.state.rsp == frame.rsp && read(stop.exit.state.rsp) == app.next_return &&
          stop.exit.state.rax == result && stop.exit.state.rdi == r.rsi && stop.exit.state.fs == r.fs,
          "wrong deferred import boundary");
    return std::array{registers(frame), registers(resumed.exit.state), registers(stop.exit.state)};
}
}

int main() try {
    deadline_options();
    menu_probe();
    guest_clock_options();
    mapping_options();
    resumed_window_input();
    heap_checkpoints();
    scoped_flip_interval();
    scoped_defaults();
    const auto objects = backing();
    {
        Application sample(objects);
        auto& segments = sample.plan.modules.front().module.segments;
        constexpr uint64_t region = 0x400000, size = 0x4000;
        segments.push_back({0, region, 0, size, 6});
        auto guest = cpu::unicorn();
        guest->map(bias + region, 2 * size, 6);
        services::ScopedDirect direct;
        services::ScopedMap mappings;
        auto protect = [&](uint64_t offset, uint64_t length, uint64_t prot) {
            return scoped_detail::protect_memory(*guest, sample.plan, mappings, direct,
                {.rdi = bias + offset, .rsi = length, .rdx = prot});
        };
        auto denied = [&](uint64_t offset, uint64_t length, uint64_t prot) {
            try { protect(offset, length, prot); }
            catch (const std::runtime_error& e) {
                check(std::string_view(e.what()) == "invalid_image_protection", "wrong protection failure");
                return;
            }
            throw std::runtime_error("accepted foreign image protection");
        };
        denied(region, size + 1, 0x12);
        denied(region, UINT64_MAX, 0x12);
        denied(region + size, 1, 0x11);
        for (auto flags : {0u, 4u, 5u}) {
            segments.back().flags = flags;
            denied(region, 1, 0x12);
        }
        check(!guest->gpu_readable(bias + region, size), "failed protection changed mapping");
        segments.back().flags = 6;
        check(!protect(region, 1, 0x12) && guest->gpu_writable(bias + region, size), "image write");
        segments.back().flags = 4;
        check(!protect(region, size, 0x11) && guest->gpu_readable(bias + region, size) &&
              !guest->gpu_writable(bias + region, size), "image read");

        constexpr auto base = services::ScopedVm::base;
        constexpr uint64_t slot = 0x100000;
        guest->map(slot, size, 6);
        check(!direct.dispatch(services::scoped_direct_nids[1], guest->memory(),
                               {.rdi=6*size, .rdx=3, .rcx=slot}), "direct allocation");
        auto map = [&](uint64_t offset, uint64_t length, uint32_t protection) {
            guest->write(slot, std::bit_cast<std::array<uint8_t, 8>>(base + offset));
            check(!mappings.map(*guest, {.rdi=slot, .rsi=length, .rdx=protection, .rcx=0x10, .r8=offset},
                                [&](auto a, auto n) { return a == base + offset && n == length; },
                                [&](auto a, auto n) { return direct.contains(a, n); }), "direct map");
        };
        map(0, 4*size, 0xf2);
        map(4*size, size, 0xf2);
        map(5*size, size, 0x32);
        const auto prior = mappings;
        constexpr auto offset = base - bias;
        const std::array<uint8_t, 2> marker{42, 43};
        guest->write(base + size, marker);
        check(!protect(offset, 4*size, 0xf2), "unchanged direct protection");
        check(!protect(offset + 4*size - 1, 2, 0xf2), "adjacent direct protection");
        denied(offset, 0, 0xf2);
        denied(offset, UINT64_MAX, 0xf2);
        denied(offset, size, 0xf6);
        denied(offset, size, 0x11);
        denied(offset + 5*size - 1, 2, 0xf2);
        denied(offset + 5*size, size + 1, 0x32);
        direct = {};
        denied(offset, size, 0xf2);
        std::array<uint8_t, 2> bytes{};
        guest->read(base + size, bytes);
        check(bytes == marker && guest->gpu_writable(base, 4*size) &&
              mappings.generation() == prior.generation() && mappings.mapped_bytes() == 6*size &&
              mappings.same_owner(prior, base, 4*size), "changed direct mapping");
    }
    for (bool internal : {false, true}) {
        const Application with_defaults(objects, internal ? services::agc_internal_nid : services::agc_defaults_nid);
        const auto& binding = with_defaults.plan.bindings.back();
        const auto trap = user_trap + (internal ? 70 : 68);
        check(internal ? services::agc_internal_binding(binding, trap) :
                         services::agc_defaults_binding(binding, trap), "wrong AGC import identity");
        auto guest = cpu::unicorn();
        const auto prepared = prepare_scoped_entry(*guest, with_defaults.plan, with_defaults.elf.bytes, objects);
        std::array<uint8_t, 8> slot{};
        std::array<uint8_t, 2> stub{};
        guest->read(binding.target, slot);
        guest->read(trap, stub);
        check(!guest->began_execution() && prepared.targets.at(trap) == &binding &&
              std::bit_cast<uint64_t>(slot) == trap && stub == std::array<uint8_t, 2>{0xcc, 0xc3},
              "wrong AGC defaults relocation or trap");
        auto& memory = guest->memory();
        std::array<uint8_t, 1> marker{0xa5};
        services::ScopedAgc agc;
        check(!agc.initialize(memory, bias + data + 256, 7), "AGC v7 fixture state");
        for (bool local : {false, true}) {
            check(agc.get(*guest, 7, local) == (local ? 0x51600000 : 0x51400000),
                  "missing prepared v7 defaults");
            const auto base = services::Defaults::get(*guest, 13, local);
            check(base == (local ? 0x51200000 : 0x51000000) &&
                  memory.write(base, marker) == cpu::CopyResult::protected_access &&
                  memory.write(base + 0xbfff, marker) == cpu::CopyResult::protected_access,
                  "unsafe AGC defaults mapping");
            for (uint64_t offset = 0xc000; offset < 0x10000; offset += 4096)
                check(memory.read(base + offset, marker) == cpu::CopyResult::unmapped,
                      "AGC defaults guard mapped");
        }
    }
    auto run_variant = [&](bool alternate, bool indirect, uint64_t load_bias) {
        Application variant(objects, {}, alternate, indirect, false, load_bias);
        if (indirect) {
            // A non-PLT GOT slot can be bound eagerly.
            variant.plan.bindings[1].type = 6;
            auto& relocation = variant.plan.modules.front().module.relocations[1];
            relocation.type = 6;
            relocation.plt = false;
        }
        auto guest = cpu::unicorn();
        const auto prepared = prepare_application(*guest, variant, objects);
        run_entry(*guest, variant, prepared);
    };
    // Exercise each CRT encoding with exactly the same bytes at two load addresses.
    for (uint64_t load_bias : {bias, bias + 0x1000000}) {
        run_variant(false, false, load_bias);
        run_variant(true, false, load_bias);
        run_variant(false, true, load_bias);
        run_variant(true, true, load_bias);
    }
    {
        Application padded(objects, {}, true, true, true);
        auto guest = cpu::unicorn();
        const auto prepared = prepare_application(*guest, padded, objects);
        run_entry(*guest, padded, prepared);
    }
    Application app(objects);
    auto reject = [&](auto mutate, std::string_view reason, StartupHeap arenas = StartupHeap::extended) {
        auto bad = app;
        mutate(bad);
        auto engine = cpu::unicorn();
        try {
            prepare_scoped_entry(*engine, bad.plan, bad.elf.bytes, objects, arenas);
        } catch (const std::runtime_error& e) {
            if (reason != e.what()) throw;
            std::array<uint8_t, 1> byte{};
            check(engine->memory().read(bias + data, byte) == cpu::CopyResult::unmapped, "partial mapping");
            return;
        }
        throw std::runtime_error("unsafe preparation accepted");
    };
    reject([](auto& a) { std::fill_n(a.elf.bytes.begin() + entry, 17, 0x90); }, "native_entry_unverified");
    reject([](auto& a) { a.elf.bytes[24]++; }, "native_image_mismatch");
    auto move_entry = [](Application& a, uint64_t address) {
        a.elf.put(24, address);
        a.plan.modules.front().module.entry = address;
    };
    reject([&](auto& a) { move_entry(a, data); }, "invalid_entry");
    reject([&](auto& a) { move_entry(a, 0x1ff0); }, "native_text_unverified");
    reject([](auto& a) { a.elf.bytes[entry + 19] = 16; }, "native_entry_unverified");
    reject([](auto& a) { a.elf.bytes[entry + 20] = 0xe9; }, "native_entry_unverified");
    reject([](auto& a) { a.elf.bytes[0x1301] = 0x15; }, "native_plt_unverified");
    reject([](auto& a) { a.elf.put(0x1302, int32_t(data + 32 - 0x1306)); }, "invalid_scoped_init_env");
    reject([](auto& a) { a.elf.put(entry + 21, int32_t(0x1200 - entry - 25)); }, "duplicate_initializer");
    reject([](auto& a) { a.elf.put(entry + 21, INT32_MIN); }, "native_text_unverified");
    reject([](auto& a) { a.elf.bytes[entry + 45] = 0; }, "native_entry_unverified");
    reject([](auto& a) { a.plan.modules[0].module.init = 0x1210; }, "native_init_owner_unverified");
    reject([](auto& a) { a.plan.modules[0].module.tls->align = 3; }, "invalid_scoped_tls");
    reject([](auto& a) { a.plan.modules[0].module.tls->offset++; }, "invalid_scoped_tls_template");
    reject([](auto& a) { a.plan.modules[0].module.segments.push_back({0, hle - bias, 0, page, 6}); },
           "scoped_mapping_overlap");
    for (auto address : {services::Heap::base, services::Heap::secondary_base, object_base, guard})
        reject([&](auto& a) { a.plan.modules[0].module.segments.push_back({0, address - bias, 0, page, 6}); },
               "scoped_mapping_overlap");
    using services::Heap;
    constexpr auto legacy_end = Heap::secondary_base + Heap::secondary_capacity;
    constexpr auto expanded_end = Heap::secondary_base + Heap::expanded_capacity;
    static_assert(Heap::capacity == (16u << 20) && Heap::secondary_capacity == (16u << 20) &&
                  Heap::expanded_capacity == (64u << 20));
    for (auto address : {legacy_end, expanded_end - page})
        reject([&](auto& a) { a.plan.modules[0].module.segments.push_back({0, address - bias, 0, page, 6}); },
               "scoped_mapping_overlap", StartupHeap::expanded);
    // An adjacent application page must remain available in each layout.
    // Omit the selector for the legacy case to exercise the public default.
    for (auto arenas : {StartupHeap::extended, StartupHeap::expanded}) {
        const auto end = arenas == StartupHeap::expanded ? expanded_end : legacy_end;
        auto adjacent = app;
        adjacent.plan.modules[0].module.segments.push_back({0, end - bias, 0, page, 6});
        auto guest = cpu::unicorn();
        if (arenas == StartupHeap::expanded)
            prepare_scoped_entry(*guest, adjacent.plan, adjacent.elf.bytes, objects, arenas);
        else
            prepare_scoped_entry(*guest, adjacent.plan, adjacent.elf.bytes, objects);
        std::array<uint8_t, 1> marker{0xa5}, byte{};
        auto& memory = guest->memory();
        check(memory.write(end, marker) == cpu::CopyResult::ok &&
              memory.read(end - 1, byte) == cpu::CopyResult::unmapped, "heap reserved over adjacent image");
        map_startup_heap(*guest, arenas);
        for (auto address : {Heap::base, Heap::base + Heap::capacity - 1, Heap::secondary_base, end - 1})
            check(memory.write(address, marker) == cpu::CopyResult::ok &&
                  memory.read(address, byte) == cpu::CopyResult::ok && byte == marker, "missing heap mapping");
        if (arenas == StartupHeap::expanded)
            check(memory.write(legacy_end, marker) == cpu::CopyResult::ok, "gap in expanded heap");
        check(memory.read(end, byte) == cpu::CopyResult::ok && byte == marker &&
              memory.read(end + page, byte) == cpu::CopyResult::unmapped &&
              memory.read(Heap::base + Heap::capacity, byte) == cpu::CopyResult::unmapped,
              "heap mapping exceeded arena");
    }
    // Even a qualified dependency cannot move a function to another HLE slot.
    reject([](auto& a) {
        auto& b = a.plan.bindings[2];
        b.selected->address = b.value = b.value == hle ? hle + 2 : hle;
    }, "invalid_scoped_provider");
    reject([](auto& a) { a.plan.bindings[1].selected->identity.version = "257/2"; }, "invalid_scoped_provider");
    reject([](auto& a) { a.plan.bindings[2].selected->address = ++a.plan.bindings[2].value; },
           "invalid_scoped_provider");

    {
        auto bss = app;
        bss.plan.modules.front().module.tls = loader::Segment{0, 0x3500, 0, 8, 4, 8};
        auto fresh = cpu::unicorn();
        const auto zero = prepare_scoped_entry(*fresh, bss.plan, bss.elf.bytes, objects);
        std::array<uint8_t, 8> tls{};
        check(fresh->memory().read(zero.entry.fs - 8, tls) == cpu::CopyResult::ok &&
              !std::bit_cast<uint64_t>(tls) && !fresh->began_execution(), "wrong zero-only TLS");
    }
    auto engine = cpu::unicorn();
    const auto startup = prepare_application(*engine, app, objects);
    auto read = [&]<class T = uint64_t>(uint64_t addr, T = {}) {
        std::array<uint8_t, sizeof(T)> bytes;
        engine->read(addr, bytes);
        return std::bit_cast<T>(bytes);
    };
    const auto& r = startup.entry;
    check(!engine->began_execution() && startup.constructors.empty() && startup.origin == gpu::Origin::live,
          "premature guest startup");
    const auto arg = read(r.rdi + 8);
    std::array<uint8_t, 1> byte{};
    auto& mem = engine->memory();
    for (auto base : {services::Defaults::public_base, services::Defaults::internal_base,
                      services::ScopedAgc::public_base, services::ScopedAgc::internal_base})
        check(mem.read(base, byte) == cpu::CopyResult::unmapped, "unrequested AGC defaults mapped");
    check(mem.read(bias + 0x5080, byte) != cpu::CopyResult::ok &&
          mem.write(guard, byte) == cpu::CopyResult::protected_access &&
          mem.read(top - scoped_stack_size - 1, byte) == cpu::CopyResult::unmapped, "unsafe permissions");
    check(read(app.plan.bindings[1].value, uint16_t{}) == 0xc3cc &&
          read(app.plan.bindings[2].value, uint16_t{}) == 0xc3cc &&
          read(callbacks, uint16_t{}) == 0xcccc, "wrong callable stubs");
    check(read(json_pure_virtual, uint8_t{}) == 0xcc && !read(json_allocator_vptr - 16) &&
          !read(json_allocator_vptr - 8) && mem.write(json_allocator_vptr, byte) == cpu::CopyResult::protected_access,
          "unsafe JSON allocator table");
    for (unsigned i = 0; i < 6; ++i)
        check(read(json_allocator_vptr + 8 * i) == json_pure_virtual, "wrong JSON allocator target");
    for (auto pc : {read(bias + data + 32), app.plan.bindings.back().value})
        check(startup.targets.contains(pc) && read(pc, uint8_t{}) == 0xcc &&
              read(pc + 1, uint8_t{}) != 0xc3, "unsupported return enabled");

    const auto& call = app.plan.bindings[4];
    check(read(call.target) == call.value && read(call.value, uint16_t{}) == 0xc3cc,
          "missing fallback slot or RET");
    services::FallbackKernel kernel;
    const cpu::Registers search{.rdi = arg, .rsi = 0, .rdx = app.plan.modules[0].name.size() + 1};
    check(fallback_dispatch(kernel, mem, call.value, call, search) == arg + search.rdx - 1,
          "wrong fallback memchr");
    auto invalid = [&](auto change) {
        auto copy = call;
        change(copy);
        try { fallback_dispatch(kernel, mem, call.value, copy, search); }
        catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) == "invalid_fallback_binding") return;
            throw;
        }
        throw std::runtime_error("invalid fallback accepted");
    };
    invalid([](auto& b) { b.required.module = "libkernel.prx"; });
    invalid([](auto& b) { b.selected->identity.version = "257/2"; });
    invalid([](auto& b) { b.selected->source = loader::ProviderSource::guest; });
    invalid([](auto& b) { b.deferred = true; });
    invalid([](auto& b) { ++b.value; });

    const auto fresh_objects = backing();
    const Application fresh_app(fresh_objects);
    auto fresh = cpu::unicorn();
    const auto restart = prepare_application(*fresh, fresh_app, fresh_objects);
    check(!fresh->began_execution() && !engine->began_execution() &&
          registers(restart.entry) == registers(r) && restart.argument_record == startup.argument_record,
          "restart changed entry state");

    // Compare only deterministic ranges. Each preparation generates its own stack guard.
    auto compare = [&](uint64_t address, size_t size) {
        std::vector<uint8_t> first(size), second(size);
        engine->read(address, first);
        fresh->read(address, second);
        check(first == second, "restart changed guest bytes");
    };
    compare(bias + data, 0x1080);
    compare(r.fs - 16, 24);
    compare(r.rsp, top - r.rsp);
    check(restart.targets.size() == startup.targets.size(), "restart changed trap count");
    for (const auto& [pc, binding] : startup.targets) {
        check(restart.targets.contains(pc), "restart lost trap");
        const auto* other = restart.targets.at(pc);
        check(other != binding && other->symbol == binding->symbol && other->target == binding->target &&
              other->deferred == binding->deferred, "restart reused or changed binding");
        compare(pc, 2);
    }

    // Dirty unused BSS, TLS padding and stack in just the original engine.
    for (auto addr : {bias + data + 256, r.fs - 1, r.rsp - 128}) {
        std::array<uint8_t, 1> marker{0xa5}, clean{};
        check(mem.write(addr, marker) == cpu::CopyResult::ok && read(addr, uint8_t{}) == marker[0] &&
              fresh->memory().read(addr, clean) == cpu::CopyResult::ok && !clean[0],
              "restart shared writable memory");
    }
    const auto trace = run_entry(*engine, app, startup);
    check(!fresh->began_execution() && fresh->memory().read(r.rsp - 48, byte) == cpu::CopyResult::ok &&
          !byte[0], "first execution dirtied restart stack");
    check(run_entry(*fresh, fresh_app, restart) == trace, "restart changed startup trace");
} catch (const std::runtime_error& e) {
    std::cerr << e.what() << '\n';
    return std::string_view(e.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
