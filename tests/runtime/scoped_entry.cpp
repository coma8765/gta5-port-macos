#include "scoped_entry.hpp"
#include "scoped_live.hpp"
#include "runtime/session.hpp"
#include "services/defaults.hpp"
#include "services/scoped_agc.hpp"
#include "services/init_env.hpp"

#include <iostream>
#include <sstream>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

void mapping_options() {
    auto parse = [](std::vector<std::string> flags, bool valid) {
        std::vector<char*> argv(3);
        for (auto& flag : flags) argv.push_back(flag.data());
        Checkpoints options;
        check(options.parse(static_cast<int>(argv.size()), argv.data()) == valid,
              "unexpected scoped options parse result");
        if (valid && std::ranges::find(flags,"--shader-requests") != flags.end())
            check(options.shader_requests && std::string_view(options.shader_requests) == "/requests" && options.shader_store &&
                  std::string_view(options.shader_store) == "/store", "lost shader request paths");
        return std::pair{options.extended_mappings, options.enabled()};
    };
    constexpr auto external = "--pad-stdin";
    check(parse({external}, true) == std::pair{false, false}, "pad enabled checkpoints");
    check(parse({external, "--checkpoint-load", "previous"}, true).second, "pad lost restore");
    parse({external, external}, false);
    constexpr auto deliveries = "--observe-pad-deliveries";
    {
        Checkpoints observed;
        const char* args[]{nullptr,nullptr,nullptr,deliveries,external};
        check(observed.parse(4,args,true) && observed.observe_pad, "window observation rejected");
        check(!Checkpoints{}.parse(5,args,true), "window accepted two pad sources");
        std::ostringstream out;
        services::Pad::Delivery input{33,64,false};
        observed.report_pad_delivery(out,32,input,12);
        observed.report_pad_delivery(out,33,input,12,true);
        check(out.str().empty(), "duplicate or unbounded pad trace");
        observed.report_pad_delivery(out,32,input,12,true);
        check(out.str() == "pad_delivery=33 directions=64 indexed_flips=12 confirm=0\n",
              "late window input lost");
    }
    parse({deliveries}, false);
    parse({external, deliveries, deliveries}, false);
    check(!parse({deliveries, external}, true).second, "pad observation enabled checkpoints");
    parse({external, "--checkpoint-save", "next", "--checkpoint-before-failure"}, false);
    parse({"--checkpoint-after-init", "--checkpoint-save", "next", external}, false);
    constexpr auto flag = "--extended-mappings";
    check(parse({}, true) == std::pair{false, false}, "extended mappings enabled by default");
    check(parse({flag}, true) == std::pair{true, false}, "mapping option enabled checkpoints");
    check(parse({"--checkpoint-load", "previous", flag, "--checkpoint-save", "next",
                 "--checkpoint-after-submission", "7"}, true) == std::pair{true, true},
          "lost extended mappings on resume");
    parse({flag, flag}, false);
    parse({flag, "1"}, false);
    parse({flag, "--checkpoint-save", "next"}, false);
    constexpr auto store = "--shader-store", requests = "--shader-requests";
    check(!parse({store,"/store",requests,"/requests"},true).second, "shader requests enabled checkpoints");
    check(parse({requests,"/requests",store,"/store","--checkpoint-load","previous",
                 "--gpu-capture-dir","/stream"},true).second, "lost shader request restore");
    constexpr auto limit = "--checkpoint-after-exports", save = "--checkpoint-save";
    parse({store,"/store",requests,"/requests",limit,"3",save,"new"},true);
    parse({store,"/store",requests,"/requests",limit,"3","--checkpoint-on-varied-flip",save,"new"},true);
    parse({store,"/store",requests,"/requests",limit,"3","--checkpoint-after-submission","7",save,"new"},false);
    parse({store,"/store",requests,"/requests",limit,"0",save,"new"},false);
    parse({store,"/store",requests,"/requests",limit,"3",limit,"4",save,"new"},false);
    parse({store,"/store",requests,"/requests",limit,"3"},false);
    parse({store,"/store",limit,"3",save,"new"},false);
    parse({store,"/store"},true);
    parse({requests,"/requests"},false);
    parse({store,"/store",requests},false);
    parse({store,"/store",requests,"relative"},false);
    parse({store,"relative",requests,"/requests"},false);
    parse({store,"/store",requests,"/requests",requests,"/other"},false);
    for (auto path : {"/store","/store/","/other/../store"})
        parse({store,"/store",requests,path},false);
    parse({store,"/store",requests,"/requests","--gpu-capture-dir","/requests"},false);
    parse({store,"/store",requests,"/requests","--capture-submission","file"},false);
    parse({store,"/store",requests,"/requests","--checkpoint-save","next","--checkpoint-before-failure"},false);
}

void varied_flip_options() {
    auto parse = [](std::vector<std::string> flags, bool valid) {
        std::vector<char*> argv(3);
        for (auto& flag : flags) argv.push_back(flag.data());
        Checkpoints options;
        check(options.parse(static_cast<int>(argv.size()), argv.data()) == valid,
              "unexpected varied flip parse result");
        if (valid)
            check(options.enabled() && options.varied && !options.varied_capture && options.save &&
                  std::string_view(options.save) == "next", "lost varied flip trigger");
    };
    constexpr auto flip = "--checkpoint-on-varied-flip";
    constexpr auto save = "--checkpoint-save";
    parse({save, "next", flip}, true);
    parse({"--checkpoint-load", "previous", flip, save, "next", "--gpu-capture-dir", "stream"}, true);
    parse({flip}, false);
    parse({flip, save, "next", flip}, false);
    for (auto other : {"--checkpoint-after-init", "--checkpoint-before-failure"})
        parse({flip, save, "next", other}, false);
    for (auto other : {"--checkpoint-after-calls", "--checkpoint-after-submission", "--checkpoint-before-event"})
        parse({other, "1", save, "next", flip}, false);
    parse({flip, "--checkpoint-before-import", "abcdefghijk", save, "next"}, false);
}

void shared_flip_options() {
    auto parse = [](std::vector<const char*> flags, bool valid) {
        std::vector<const char*> argv(3);
        argv.insert(argv.end(), flags.begin(), flags.end());
        Checkpoints options;
        check(options.parse(static_cast<int>(argv.size()), argv.data()) == valid,
              "unexpected shared flip parse result");
        return options;
    };
    constexpr auto flip = "--checkpoint-after-shared-flips", save = "--checkpoint-save";
    constexpr auto store = "--shader-store", requests = "--shader-requests";
    const auto disabled = parse({store, "/store"}, true);
    check(!disabled.shared_flip_due(0) && !disabled.shared_flip_due(1), "implicit shared flip trigger");
    const auto restored = parse({"--checkpoint-load", "previous", store, "/store", requests, "/requests",
                                 flip, "2", save, "next"}, true);
    check(restored.enabled() && restored.load && restored.save && !restored.varied &&
          !restored.shared_flip_due(0) && !restored.shared_flip_due(1) && restored.shared_flip_due(2) &&
          !restored.shared_flip_due(3), "wrong per-run shared flip boundary");
    const auto maximum = parse({store, "/store", save, "next", flip, "18446744073709551615"}, true);
    check(!maximum.shared_flip_due(0) && maximum.shared_flip_due(UINT64_MAX), "shared flip count narrowed");
    for (auto n : {"0", "-1", "+1", "1x", "18446744073709551616"})
        parse({store, "/store", save, "next", flip, n}, false);
    parse({store, "/store", flip, "1"}, false);
    parse({save, "next", flip, "1"}, false);
    parse({store, "/store", save, "next", flip}, false);
    for (auto other : {"--checkpoint-after-init", "--checkpoint-before-failure", "--checkpoint-before-deadline",
                       "--checkpoint-on-varied-flip", "--pad-stdin"})
        parse({store, "/store", save, "next", flip, "1", other}, false);
    for (auto other : {flip, "--checkpoint-after-calls", "--checkpoint-after-submission",
                       "--checkpoint-before-event", "--capture-submission", "--capture-varied-flip"})
        parse({store, "/store", other, "1", save, "next", flip, "2"}, false);
    parse({store, "/store", save, "next", flip, "1", "--checkpoint-before-import", "abcdefghijk"}, false);
    parse({store, "/store", requests, "/requests", save, "next", flip, "1", "--checkpoint-after-exports", "1"}, false);
}

void deadline_options() {
    using namespace std::chrono_literals;
    auto parse = [](std::vector<const char*> flags, bool valid) {
        flags.insert(flags.begin(), 3, nullptr);
        Checkpoints options;
        check(options.parse(static_cast<int>(flags.size()), flags.data()) == valid,
              "unexpected deadline checkpoint parse result");
        if (valid)
            check(options.enabled() && options.before_deadline && options.save &&
                  std::string_view(options.save) == "next", "lost deadline checkpoint");
        return options;
    };
    constexpr auto deadline = "--checkpoint-before-deadline", save = "--checkpoint-save";
    constexpr auto flip = "--checkpoint-on-varied-flip", exports = "--checkpoint-after-exports";
    const auto only = parse({deadline, save, "next"}, true);
    check(!only.varied && !only.exports, "deadline enabled other triggers");
    const auto limit = std::chrono::steady_clock::time_point{} + 60s;
    check(!Checkpoints{}.deadline_due(limit-30s, limit), "deadline enabled by default");
    check(!only.deadline_due(limit-31s, limit) && only.deadline_due(limit-30s, limit) &&
          only.deadline_due(limit-1ns, limit) && !only.deadline_due(limit, limit) &&
          !only.deadline_due(limit+1s, limit), "incorrect deadline window");
    check(parse({save, "next", flip, deadline}, true).varied, "lost varied trigger");
    for (bool varied : {false, true}) {
        std::vector<const char*> flags{"--checkpoint-load", "previous", deadline, save, "next",
                                       "--shader-store", "/store", "--shader-requests", "/requests", exports, "3"};
        if (varied) flags.push_back(flip);
        const auto resumed = parse(flags, true);
        check(resumed.load && resumed.exports == 3 && resumed.varied == varied, "lost combined deadline triggers");
    }
    parse({deadline}, false);
    parse({deadline, save, "next", deadline}, false);
    parse({deadline, save, "next", exports, "3"}, false);
    for (auto other : {"--checkpoint-after-init", "--checkpoint-before-failure"})
        parse({deadline, save, "next", other}, false);
    for (auto other : {"--checkpoint-after-calls", "--checkpoint-after-submission", "--checkpoint-before-event"})
        parse({other, "1", save, "next", deadline}, false);
    parse({deadline, "--checkpoint-before-import", "abcdefghijk", save, "next"}, false);
}

void varied_capture_options() {
    auto parse = [](std::vector<const char*> flags, bool valid) {
        flags.insert(flags.begin(), 3, nullptr);
        Checkpoints options;
        check(options.parse(static_cast<int>(flags.size()), flags.data()) == valid,
              "unexpected varied capture parse result");
        if (valid)
            check(options.varied_capture && std::string_view(options.varied_capture) == "frame.ppm" &&
                  !options.varied && !options.save && !options.restored_display, "lost independent varied capture");
        return options;
    };
    constexpr auto capture = "--capture-varied-flip", save = "--checkpoint-save";
    check(!parse({capture, "frame.ppm"}, true).enabled(), "capture enabled checkpoints");
    const auto resumed = parse({"--checkpoint-load", "previous", "--shader-store", "/store",
                                capture, "frame.ppm", "--shader-requests", "/requests", "--pad-stdin"}, true);
    check(resumed.load && resumed.shader_store && resumed.shader_requests && resumed.pad_stdin,
          "capture lost restore, shader or pad options");
    constexpr auto gate = "--capture-after-pad-poll";
    const auto neutral = parse({capture, "frame.ppm", gate, "32"}, true);
    check(!neutral.observe_pad && !neutral.pad_stdin && !neutral.pad_capture_ready({31, 0}) &&
          !neutral.pad_capture_ready({32, 64}) && neutral.pad_capture_ready({32, 0}),
          "incorrect neutral pad gate");
    check(resumed.pad_capture_ready({0, 64}) && !resumed.observe_pad, "implicit pad monitoring");
    parse({capture, "frame.ppm", gate, "1", gate, "2"}, false);
    parse({capture}, false);
    parse({capture, ""}, false);
    parse({capture, "frame.ppm", capture, "other.ppm"}, false);
    parse({capture, "frame.ppm", save, "next"}, false);
    parse({capture, "frame.ppm", "--gpu-capture-dir", "stream"}, false);
    parse({"--capture-submission", "file", capture, "frame.ppm"}, false);
    for (auto stop : {"--checkpoint-on-varied-flip", "--checkpoint-after-init", "--checkpoint-before-failure"})
        parse({capture, "frame.ppm", save, "next", stop}, false);
    for (auto stop : {"--checkpoint-after-calls", "--checkpoint-after-submission", "--checkpoint-before-event"})
        parse({stop, "1", save, "next", capture, "frame.ppm"}, false);
    parse({capture, "frame.ppm", save, "next", "--checkpoint-before-import", "abcdefghijk"}, false);
    parse({capture, "frame.ppm", save, "next", "--checkpoint-after-exports", "1",
           "--shader-store", "/store", "--shader-requests", "/requests"}, false);
}

void restored_display_options() {
    auto parse = [](std::vector<const char*> flags, bool valid) {
        flags.insert(flags.begin(), 3, nullptr);
        Checkpoints options;
        check(options.parse(static_cast<int>(flags.size()), flags.data()) == valid,
              "unexpected restored display parse result");
        if (valid)
            check(options.restored_display && std::string_view(options.restored_display) == "frame.ppm" &&
                  options.load && !options.varied && !options.varied_capture && !options.save,
                  "lost independent restored display capture");
    };
    constexpr auto capture = "--capture-restored-display", load = "--checkpoint-load";
    parse({load, "previous", capture, "frame.ppm"}, true);
    parse({capture, "frame.ppm", load, "previous", "--extended-mappings", "--shader-store", "/store"}, true);
    parse({capture, "frame.ppm"}, false);
    parse({load, "previous", capture}, false);
    parse({load, "previous", capture, ""}, false);
    parse({load, "previous", capture, "frame.ppm", "--checkpoint-save", "next", "--checkpoint-on-varied-flip"}, false);
    parse({load, "previous", capture, "frame.ppm", "--pad-stdin"}, false);
    parse({load, "previous", capture, "frame.ppm", "--checkpoint-observe-from", "1"}, false);
    parse({load, "previous", capture, "frame.ppm", "--shader-store", "/store", "--shader-requests", "/requests"}, false);
    for (auto other : {capture, "--capture-varied-flip", "--capture-submission", "--gpu-capture-dir"})
        parse({load, "previous", capture, "frame.ppm", other, "output"}, false);
}

void scoped_flip_deadline() {
    using namespace std::chrono_literals;
    using Time = ScopedFlipDeadline::Time;
    ScopedFlipDeadline budget;
    Checkpoints options;
    const auto start = Time{} + 1h;
    const auto limit = start + 6min;
    const auto flip = start + 2min;
    check(budget.after_flip(options,false,1,limit,flip) == limit, "headless run extended");
    check(budget.after_flip(options,true,0,limit,flip) == flip + 6min, "window did not renew");
    check(budget.after_flip(options,true,1,limit,limit) == limit, "revived expired session");
    options.save = "state";
    check(budget.after_flip(options,true,1,limit,flip) == limit, "checkpoint extended");
    options.save = nullptr;
    options.varied_capture = "output";
    options.capture_after_pad_poll = 3;
    check(budget.after_flip(options,true,1,limit,flip) == limit, "neutral capture extended");
    options.pad_stdin = true;
    check(budget.after_flip(options,false,0,limit,flip) == limit, "missing input extended");
    const auto next = budget.after_flip(options,false,1,limit,flip);
    check(next == flip + 6min, "first delivery not tracked");
    check(budget.after_flip(options,false,1,next,flip+1min) == next, "duplicate poll extended");
    const auto last = budget.after_flip(options,false,4,next,flip+2min);
    check(last == flip + 8min, "skipped poll did not advance");
    check(budget.after_flip(options,false,5,last,flip+3min) == last, "capture exceeded poll budget");
}

void scoped_retirement_deadline() {
    using namespace std::chrono_literals;
    using Time = ScopedFlipDeadline::Time;
    const auto start = Time{} + 1h;
    const auto limit = start + 6min;
    for (unsigned mask = 0; mask < 8; ++mask) {
        Checkpoints options;
        options.varied_capture = (mask & 1) ? "output" : nullptr;
        options.pad_stdin = (mask & 2) != 0;
        options.capture_after_pad_poll = (mask & 4) ? 2 : 0;
        ScopedFlipDeadline budget;
        check(budget.after_retirement(options, false, limit, start + 1min, 375ms) ==
                  (mask == 7 ? limit + 375ms : limit), "wrong scripted retirement eligibility");
    }

    for (bool interactive : {false, true}) {
        ScopedFlipDeadline budget;
        Checkpoints options;
        if (!interactive) {
            options.varied_capture = "output";
            options.pad_stdin = true;
            options.capture_after_pad_poll = 2;
        }
        options.save = "state";
        check(budget.after_retirement(options, interactive, limit, start, 1min) == limit,
              "checkpoint gained retirement credit");
        options.save = nullptr;
        for (auto now : {limit, limit + 1s})
            check(budget.after_retirement(options, interactive, limit, now, 1min) == limit,
                  "retirement revived expired interval");
        for (auto pause : {0s, -1s})
            check(budget.after_retirement(options, interactive, limit, start, pause) == limit,
                  "nonpositive pause changed deadline");

        auto current = limit;
        for (int i = 1; i <= 5; ++i) {
            current = budget.after_retirement(options, interactive, current, start + i * 5min, 5min);
            check(current == limit + (i == 5 ? 24min : i * 5min), "wrong cumulative pause credit");
        }
        const auto flip = start + 26min;
        if (!interactive) {
            check(budget.after_flip(options, false, 0, current, flip) == current &&
                  budget.after_retirement(options, false, current, flip, 1s) == current,
                  "undelivered poll reset retirement budget");
        }
        const auto renewed = budget.after_flip(options, interactive, interactive ? 0 : 1, current, flip);
        check(renewed == flip + 6min, "presentation failed to renew interval");
        const auto capped = budget.after_retirement(options, interactive, renewed, flip + 1s, 30min);
        check(capped == renewed + 24min, "renewed interval missing fresh retirement cap");
        if (!interactive) {
            check(budget.after_flip(options, false, 1, capped, flip + 2s) == capped &&
                  budget.after_retirement(options, false, capped, flip + 2s, 1s) == capped,
                  "duplicate poll reset retirement budget");
            const auto last = budget.after_flip(options, false, 2, capped, capped - 1min);
            check(last == capped + 5min, "second delivery failed to renew interval");
            const auto final_cap = budget.after_retirement(options, false, last, capped, 24min);
            check(final_cap == last + 24min &&
                  budget.after_flip(options, false, 3, final_cap, final_cap - 1min) == final_cap &&
                  budget.after_retirement(options, false, final_cap, final_cap - 1min, 1s) == final_cap,
                  "poll beyond capture target reset retirement budget");
        }
    }
}

void scoped_flip_interval() {
    using Clock = std::chrono::steady_clock;
    constexpr uint64_t pc = 0x100000;
    auto engine = cpu::unicorn();
    engine->map(pc, 4096, 1);
    engine->write(pc, std::array<uint8_t, 3>{0xcc, 0xcc, 0xcc});
    const auto thread = engine->create({.rip = pc});
    const std::array<runtime::Trap, 3> traps{{{pc, pc + 1}, {pc + 1, pc + 2}, {pc + 2, pc + 3}}};
    const auto deadline = Clock::now() + std::chrono::seconds(2);
    runtime::Session session(*engine, std::array{thread}, 8, 1, deadline);
    auto next = [&](uint64_t expected) {
        const auto event = session.dispatch(traps);
        check(event.exit.reason == cpu::Reason::service && event.exit.trap_pc == expected &&
              session.ticks() == 1, "wrong scoped flip interval progress");
    };
    next(pc);
    session.begin_scoped_flip_interval();
    check(!session.ticks() && session.current_deadline() == deadline, "flip changed deadline or retained ticks");
    next(pc + 1);
    session.begin_scoped_flip_interval(deadline + std::chrono::minutes(1));
    check(!session.ticks() && session.current_deadline() == deadline + std::chrono::minutes(1),
          "interactive flip did not update deadline");
    next(pc + 2);
    session.account_scoped_host_pause(deadline + std::chrono::minutes(2));
    check(session.current_deadline() == deadline + std::chrono::minutes(2) && session.ticks() == 1,
          "host credit changed dispatch budget or failed to extend deadline");
    const auto stop = session.dispatch(traps);
    check(stop.exit.reason == cpu::Reason::cancelled && stop.exit.detail == "dispatch_limit" &&
          stop.exit.state.rip == pc + 3 && session.ticks() == 1, "unrenewed flip interval exceeded budget");
}

// Generated ELF headers, with identity file/virtual offsets.
struct Elf {
    std::vector<uint8_t> bytes = std::vector<uint8_t>(0xb000);
    template<class T> void put(size_t at, T value) {
        check(at + sizeof(T) <= bytes.size(), "fixture overflow");
        std::memcpy(bytes.data() + at, &value, sizeof(T));
    }
    explicit Elf(uint16_t type) {
        put(0, 0x464c457fu);
        bytes[4] = 2;
        bytes[5] = bytes[6] = 1;
        put(7, uint16_t{0x209});
        put(16, type);
        bytes[18] = 62;
        bytes[32] = bytes[52] = 64;
        bytes[54] = 56;
    }
    void segment(uint32_t kind, uint32_t flags, uint64_t at, uint64_t size, uint64_t mem) {
        const auto ph = 64 + bytes[56]++ * 56;
        put(ph, kind);
        put(ph + 4, flags);
        put(ph + 8, at);
        put(ph + 16, at);
        put(ph + 32, size);
        put(ph + 40, mem);
        put(ph + 48, uint64_t{8});
    }
};

// Small synthetic data provider with one shared RTTI node and stop.
services::NativeObjects backing() {
    Elf lib(0xfe18);
    lib.segment(1, 1, 0x1000, 4096, 4096);
    lib.segment(1, 4, 0x2000, 4096, 4096);
    lib.segment(1, 6, 0x3000, 8192, 16384);
    lib.segment(1, 0, 0x7000, 16384, 16384);
    uint32_t name = 1, count = 1;
    auto text = [&](std::string s) {
        const auto at = name;
        std::memcpy(lib.bytes.data() + 0x7000 + name, s.c_str(), s.size() + 1);
        name += s.size() + 1;
        return at;
    };
    auto symbol = [&](std::string nid, uint64_t at, uint64_t size) {
        const auto sym = 0x7400 + count++ * 24;
        lib.put(sym, text(nid + "#D#A"));
        lib.put(sym + 4, 0x10311u);
        lib.put(sym + 8, at);
        lib.put(sym + 16, size);
    };
    uint64_t rela = 0x9000;
    auto ptr = [&](uint64_t at, uint64_t value) {
        lib.put(rela, at);
        lib.put(rela + 8, uint64_t{8});
        lib.put(rela + 16, value);
        rela += 24;
    };
    symbol("P330P3dFF68", 0x2000, 4);
    symbol("FQ9NFbBHb5Y", 0x2010, 8);
    unsigned i = 0;
    for (auto nid : {"1TDo-ImqkJc", "2sWzhYqFH4E", "H8AprKeZtNg"}) {
        const auto s = 0x3000 + 512 * i, buf = 0x5000 + 256 * i;
        symbol(nid, s, 456);
        for (int j = 1; j <= 5; ++j) ptr(s + j * 8, buf + (j == 2 ? 256 : 0));
        ptr(s + 48, s + 126);
        ptr(s + 56, s + 68);
        ++i;
    }
    symbol("5PfqUBaQf4g", 0x5400, 96);
    symbol("wiR+rIcbnlc", 0x5500, 24);
    symbol("H4fcpQOpc08", 0x5600, 4);
    int bss = 0x5700;
    for (auto nid : {"Qoo175Ig+-k", "Cv+zC4EjGMA", "eVFYZnYNDo0", "E14mW8pVpoE"})
        symbol(nid, bss += 8, 8);
    int vt = 0x4000;
    auto table = [&](const char* nid, int size) {
        symbol(nid, vt, size);
        ptr(vt + 8, 0x3800);
        for (int j = 16; j < size; j += 8) ptr(vt + j, 0x1000);
        vt += 128;
    };
    for (auto nid : {"byV+FWlAnB4", "pZ9WXcClPO8", "9ByRMdo7ywg"}) table(nid, 80);
    for (auto nid : {"apHKv46QaCw", "-L+-8F0+gBc", "yLE5H3058Ao"}) table(nid, 48);
    table("aK1Ymf-NhAs", 104);
    table("1kZFcktOm+s", 112);
    ptr(0x3800, 0x4010);
    ptr(0x3808, 0x2020);
    lib.bytes[0x2020] = 'X';
    lib.put(0x7800, 1u);
    lib.put(0x7804, count);
    const auto libc = text("libc");
    const uint64_t tags[]{0x61000043, (257ull << 32) + libc, 0x61000047, (0x30001ull << 32) + libc,
                          14, text("libc.prx"), 5, 0x7000, 10, name, 6, 0x7400, 11, 24, 4, 0x7800,
                          7, 0x9000, 8, rela - 0x9000, 9, 24, 0, 0};
    std::memcpy(lib.bytes.data() + 0x8000, tags, sizeof(tags));
    lib.segment(2, 0, 0x8000, sizeof(tags), sizeof(tags));
    return {lib.bytes, object_base};
}

constexpr uint64_t bias = 0x800000, data = 0x4000, entry = 0x1100, hle = traps + 3 * page;

struct Application {
    Elf elf{0xfe10};
    loader::Plan plan;
    Application(const services::NativeObjects& objects, std::string_view defaults_nid = {}) {
        using namespace loader;
        elf.put(24, entry);
        elf.segment(1, 1, 0x1000, 4096, 4096);
        elf.segment(1, 6, data, 256, 0x1080);
        elf.segment(1, 0, 0x5080, 128, 128);
        elf.segment(7, 4, data, 8, 13);
        auto emit = [&](unsigned offset, std::initializer_list<uint8_t> code) {
            std::copy(code.begin(), code.end(), elf.bytes.begin() + entry + offset);
        };
        emit(0, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x50,
                 0x44, 0x8b, 0x37, 0x48, 0x89, 0xf3, 0x4c, 0x8d, 0x7f, 8});
        emit(25, {0x48, 0x89, 0xdf});
        emit(33, {0x48, 0x8b, 0x3d});
        auto call = [&](unsigned offset, int target) {
            emit(offset, {0xe8});
            elf.put(entry + offset + 1, int32_t(target - int(entry + offset + 5)));
        };
        call(20, 0x1300);
        call(28, 0x1310);
        call(40, 0x1310);
        call(45, 0x1200);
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
        image.bias = bias;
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
            b.target = bias + b.offset;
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
        const auto catalog = scoped_profile(&objects);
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
    rejects("agc_state_unreadable", [&] { agc.initialize(memory, 0, 13); });
    rejects("unsupported_agc_state", [&] { agc.initialize(memory, state, 13); });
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
          services::init_env(mem, frame, init.target, r.rip + 25), "wrong init_env boundary");

    // Simulate only the handler result. The engine must execute the actual
    // RET, then the guest must forward the saved exit callback to the next PLT.
    constexpr uint64_t result = 0x1234;
    engine.set_rax(thread, result);
    const auto resumed = session.dispatch({}, r.rip + 25);
    check(resumed.thread == thread && resumed.exit.reason == cpu::Reason::stopped &&
          resumed.exit.state.rip == r.rip + 25 && resumed.exit.state.rsp == frame.rsp + 8 &&
          resumed.exit.state.rax == result && resumed.exit.state.fs == r.fs, "guest RET failed");
    const auto stop = session.dispatch(allowed);
    check(stop.thread == thread && stop.exit.reason == cpu::Reason::service &&
          stop.exit.trap_pc == lazy && stop.exit.state.rip == lazy + 1 &&
          stop.exit.state.rsp == frame.rsp && read(stop.exit.state.rsp) == r.rip + 33 &&
          stop.exit.state.rax == result && stop.exit.state.rdi == r.rsi && stop.exit.state.fs == r.fs,
          "wrong deferred import boundary");
    return std::array{registers(frame), registers(resumed.exit.state), registers(stop.exit.state)};
}
}

int main() try {
    mapping_options();
    varied_flip_options();
    shared_flip_options();
    deadline_options();
    varied_capture_options();
    restored_display_options();
    scoped_flip_deadline();
    scoped_retirement_deadline();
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
        auto protect = [&](uint64_t offset, uint64_t length, uint64_t prot) {
            return scoped_detail::protect_image(*guest, sample.plan,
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
    Application app(objects);
    auto reject = [&](auto mutate, std::string_view reason) {
        auto bad = app;
        mutate(bad);
        auto engine = cpu::unicorn();
        try {
            prepare_scoped_entry(*engine, bad.plan, bad.elf.bytes, objects);
        } catch (const std::runtime_error& e) {
            if (reason != e.what()) throw;
            std::array<uint8_t, 1> byte{};
            check(engine->memory().read(bias + data, byte) == cpu::CopyResult::unmapped, "partial mapping");
            return;
        }
        throw std::runtime_error("unsafe preparation accepted");
    };
    reject([](auto& a) { a.elf.bytes[24]++; }, "scoped_image_mismatch");
    reject([](auto& a) { a.elf.bytes[entry + 45] = 0; }, "native_entry_unverified");
    reject([](auto& a) { a.plan.modules[0].module.init = 0x1210; }, "native_init_owner_unverified");
    reject([](auto& a) { a.plan.modules[0].module.tls->align = 3; }, "invalid_scoped_tls");
    reject([](auto& a) { a.plan.modules[0].module.tls->offset++; }, "invalid_scoped_tls_template");
    reject([](auto& a) { a.plan.modules[0].module.segments.push_back({0, hle - bias, 0, page, 6}); },
           "scoped_mapping_overlap");
    for (auto address : {services::Heap::base, services::Heap::secondary_base, object_base, guard})
        reject([&](auto& a) { a.plan.modules[0].module.segments.push_back({0, address - bias, 0, page, 6}); },
               "scoped_mapping_overlap");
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
    const auto startup = prepare_scoped_entry(*engine, app.plan, app.elf.bytes, objects);
    auto read = [&]<class T = uint64_t>(uint64_t addr, T = {}) {
        std::array<uint8_t, sizeof(T)> bytes;
        engine->read(addr, bytes);
        return std::bit_cast<T>(bytes);
    };
    const auto& r = startup.entry;
    check(!engine->began_execution() && startup.constructors.empty() && startup.origin == gpu::Origin::live,
          "premature guest startup");
    check(r.rip == bias + entry && r.rsp % 16 == 8 && r.rdi == r.rsp + 8 && r.rsi == callbacks + 1 &&
          read(r.rsp) == callbacks && read(r.rdi) == 1 && !read(r.rdi + 16), "wrong entry ABI");
    const auto arg = read(r.rdi + 8);
    check(startup.argument_record == std::vector<uint64_t>{1, arg, 0} &&
          read(arg, std::array<char, 10>{}) == std::to_array("generated"), "wrong argument record");
    check(read(r.fs) == r.fs && read(r.fs - 16) == bias + 0x1300 && !read(r.fs - 8), "wrong TLS");
    check(read(bias + 0x5078) == bias + 0x1200 && read(bias + data + 8) == app.plan.bindings[0].value,
          "missing tail or object relocation");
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
    const auto restart = prepare_scoped_entry(*fresh, fresh_app.plan, fresh_app.elf.bytes, fresh_objects);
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
