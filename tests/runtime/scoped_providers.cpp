#include "provider_catalog.hpp"
#include "scoped_compare_progress.hpp"
#include "scoped_driver.hpp"
#include "runtime/generated_startup.hpp"
#include "services/scoped_json.hpp"
#include "services/scoped_vsnprintf.hpp"

#include <bit>
#include <cstring>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
constexpr uint64_t text = 0x400000, slots = 0x410000, output = slots + 0x380;
constexpr uint64_t model = slots + 0x400, token = 0x100000100;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

void comparison_progress() {
    std::unique_ptr<std::FILE, decltype(&std::fclose)> file(std::tmpfile(), &std::fclose);
    check(bool(file), "comparison trace file");
    {
        ScopedCompareProgress stats(file.get());
        constexpr uint64_t site = 987654321, left = 123456789, right = 987123654;
        auto add = [&](uint64_t flip, uint64_t a, uint64_t b, uint64_t count, uint32_t value) {
            stats.observe(flip, 3, site, "pXvbDfchu6k", {.rdi=a, .rsi=b, .rdx=count}, value);
        };
        add(125, left, right, 0, 0);
        add(127, left, right, 16, UINT32_MAX);
        add(127, left+1, right-1, 256, 1);
        add(127, left, right, 257, 0);
        stats.observe(128, 4, site, "ignored", {}, 0);
        for (unsigned i=0; i<65; ++i) add(128, left+i, right, 1, 0);
        stats.observe(128, 3, site, "Ovb2dSJOAuE", {}, UINT32_MAX-1);
        for (unsigned i=0; i<63; ++i) stats.observe(129, 4, site+i, "AV6ipCNa4Rw", {}, 1);
        for (unsigned i=0; i<32769; ++i) add(256, left, right, 4, 1);
        // Startup filled the table. Keep the active site and recycle inactive
        // slots, including when a previously evicted caller appears again.
        for (unsigned i=0; i<15100; ++i) stats.observe(257, 7, site, "pXvbDfchu6k", {}, 0);
        stats.observe(257, 3, site, "Ovb2dSJOAuE", {}, 0);
        add(257, left, right, 4, 1);
        stats.observe(384, 7, site, "pXvbDfchu6k", {}, 1);
        stats.observe(384, 4, site, "AV6ipCNa4Rw", {}, 1);
    }
    std::rewind(file.get());
    char line[512];
    std::string trace;
    while (std::fgets(line, sizeof(line), file.get())) trace += line;
    check(trace.starts_with("COMPARE_PROGRESS batch=1 first=125 last=127 site=1 thread=3 op=strncasecmp "
        "calls=4 lt=1 eq=2 gt=1 pairs=2 repeats=1 left_up=1 left_down=1 right_up=1 right_down=1 limits=1,1,1,1\n"),
        "comparison result buckets");
    for (auto expected : {"batch=2 first=128 last=129 site=1", "pairs=64 repeats=0",
                          "op=strcmp calls=1 lt=1", "COMPARE_OVERFLOW batch=2 first=128 last=129 dropped=1",
                          "op=strncasecmp calls=32768", "batch=4 first=256 last=257 site=1 thread=3 op=strncasecmp calls=2 ",
                          "batch=4 first=256 last=257 site=65 thread=7 op=strncasecmp calls=15100 ",
                          "batch=4 first=256 last=257 site=66 thread=3 op=strcmp calls=1 ",
                          "batch=5 first=384 last=384 site=65 thread=7 op=strncasecmp calls=1 ",
                          "batch=5 first=384 last=384 site=67 thread=4 op=strcasecmp calls=1 "})
        check(trace.find(expected) != std::string::npos, "comparison progress windows");
    check(trace.find("COMPARE_OVERFLOW") == trace.rfind("COMPARE_OVERFLOW"), "overflow only when all sites active");
    for (auto secret : {"987654321", "123456789", "987123654", "ignored", "pXvbDfchu6k"})
        check(trace.find(secret) == std::string::npos, "comparison diagnostic exposure");
}

void stops(std::string_view reason, auto invoke) {
    try {
        invoke();
    } catch (const std::runtime_error& error) {
        if (reason == error.what()) return;
        throw;
    }
    throw std::runtime_error("scoped call unexpectedly returned");
}

template<class T> T load(cpu::Engine& engine, uint64_t address) {
    std::array<uint8_t, sizeof(T)> bytes{};
    engine.read(address, bytes);
    return std::bit_cast<T>(bytes);
}

void sincos_outputs(cpu::Engine& engine, unsigned thread, uint64_t pc) {
    constexpr auto s = output + 64, c = s + 16;
    constexpr uint32_t marker = 0xa5a5a5a5;
    using Region = std::array<uint32_t, 5>;
    const auto original = load<Region>(engine, s);
    const Region poison{marker, marker, marker, marker, marker};
    auto store = [&](Region values) {
        engine.write(s, std::bit_cast<std::array<uint8_t, sizeof(Region)>>(values));
    };
    auto invoke = [&](uint32_t bits, uint64_t sine, uint64_t cosine) {
        engine.set_scalar_result(thread, std::bit_cast<float>(bits));
        check(primary_scalar(engine, thread, pc, services::sincosf_nid, {.rdi=sine, .rsi=cosine}),
              "scoped sincosf dispatch");
    };
    store(poison);
    check(!primary_scalar(engine, thread, pc + 1, services::sincosf_nid, {.rdi=s, .rsi=c}) &&
          load<Region>(engine, s) == poison, "sincosf trap mismatch");
    for (auto bits : {0u, 0x80000000u}) {
        invoke(bits, s + 4, s);
        check(load<Region>(engine, s) == Region{0x3f800000, bits, marker, marker, marker},
              "sincosf reversed pair signed zero");
    }
    store(poison);
    invoke(0x3f800000, c, s);
    check(load<float>(engine, s) == std::cos(1.f) && load<float>(engine, c) == std::sin(1.f) &&
          load<uint32_t>(engine, s + 4) == marker, "sincosf split finite outputs");
    for (auto bits : {0x7f800000u, 0xff800000u, 0x7fc12345u, 0xff801234u}) {
        const auto quiet = (bits & 0x7fffff) ? bits | 0x400000u : 0xffc00000u;
        store(poison);
        invoke(bits, s, c);
        check(load<Region>(engine, s) == Region{quiet, marker, marker, marker, quiet},
              "sincosf split quiet NaN outputs");
        invoke(bits, s, s + 4);
        check(load<uint32_t>(engine, s) == quiet && load<uint32_t>(engine, s + 4) == quiet,
              "sincosf adjacent quiet NaN outputs");
        stops("unsupported_sincosf_argument", [&] {
            services::guest_sincosf(engine.memory(), std::bit_cast<float>(bits), s, s + 4);
        });
    }
    store(poison);
    const auto protected_word = load<uint32_t>(engine, text);
    stops("sincosf_write_denied", [&] { invoke(0x7f800000, s, text); });
    stops("sincosf_write_denied", [&] { invoke(0, text, s); });
    stops("sincosf_write_denied", [&] { invoke(0, s, slots + 4096); });
    for (auto bad : {uint64_t{0}, s, s + 2, uint64_t{UINT64_MAX - 1}})
        stops("unsupported_sincosf_outputs", [&] { invoke(0, s, bad); });
    stops("unsupported_sincosf_outputs", [&] { services::guest_sincosf(engine.memory(), 1.f, s, c); });
    check(load<Region>(engine, s) == poison && load<uint32_t>(engine, text) == protected_word,
          "sincosf invalid outputs published");
    store(original);
}

void json_lifecycle(cpu::Engine& engine) {
    constexpr std::array<std::string_view, 9> expected{
        "-hJRce8wn1U", "OcAgPxcq5Vk", "WSOuge5IsCg", "I2QC8PYhJWY", "Eu95jmqn5Rw",
        "cK6bYHf-Q5E", "RujUxbr3haM", "IXW-z8pggfg", "PR5k1penBLM"};
    check(services::scoped_json_nids == expected, "JSON export identity");
    const auto& [alloc_ctor, alloc_dtor, params_ctor, set_alloc, set_size,
                 ctor, dtor, init, term] = expected;
    constexpr uint64_t allocator = slots + 0xb00, params = allocator + 16;
    constexpr uint64_t self = params + 48, other = self + 1, vptr = slots + 0xc00;
    constexpr uint64_t invalid = 0x80848120, already = 0x80848111, inactive = 0x80848110;
    services::ScopedJson json;
    auto call = [&](std::string_view id, uint64_t object, uint64_t a = 0, uint64_t b = 0) {
        return json.dispatch(id, engine.memory(), {.rdi = object, .rsi = a, .rdx = b}, vptr);
    };
    using Page = std::array<uint8_t, 4096>;
    const auto original = load<Page>(engine, slots);
    std::array<uint8_t, 80> poison;
    poison.fill(0xa5);
    engine.write(allocator, poison);
    check(!call(alloc_ctor, allocator) && load<uint64_t>(engine, allocator) == vptr &&
          load<uint8_t>(engine, allocator + 8) == 0xa5, "JSON allocator guest vptr");
    using Params = std::array<uint64_t, 5>;
    check(!call(params_ctor, params) && load<Params>(engine, params) == Params{0,0,0,2,0} &&
          load<uint8_t>(engine, params + 40) == 0xa5, "JSON parameter defaults");
    check(!call(ctor, self) && !load<uint8_t>(engine, self) && load<uint8_t>(engine, other) == 0xa5 &&
          !call(ctor, other) && call(term, self) == inactive, "JSON initializer byte");
    check(call(init, self) == invalid && call(init, self, params) == invalid &&
          !load<uint8_t>(engine, self), "JSON missing parameters or allocator");
    engine.write(params + 24, std::array<uint8_t, 1>{3});
    check(!call(set_alloc, params, allocator, token) && !call(set_size, params, token + 1) &&
          load<Params>(engine, params) == Params{allocator,token,token+1,3,0} &&
          call(init, self, params) == invalid, "JSON parameter setters and invalid format");
    engine.write(params + 24, std::array<uint8_t, 1>{2});
    engine.write(slots + 4096 - poison.size(), poison);
    const auto before = load<Page>(engine, slots);
    stops("invalid_json_memory", [&] { call(params_ctor, slots + 4096 - 32); });
    stops("invalid_json_memory", [&] { call(init, text, params); });
    stops("unsupported_json_call", [&] { call("qQZGdYkEytk", self); }); // D2 is outside this scope.
    check(load<Page>(engine, slots) == before, "JSON rejected call mutated guest memory");
    check(!call(init, self, params) && load<uint8_t>(engine, self) == 1 &&
          call(init, self) == already && call(init, other, params) == already &&
          !load<uint8_t>(engine, other) && call(term, other) == inactive,
          "JSON duplicate initialization or wrong owner");
    services::ScopedJson independent;
    check(!independent.dispatch(init, engine.memory(), {.rdi = other, .rsi = params}, vptr) &&
          !independent.dispatch(term, engine.memory(), {.rdi = other}, vptr) &&
          !call(term, self) && !load<uint8_t>(engine, self) && call(term, self) == inactive,
          "JSON session isolation and termination");
    check(!call(init, other, params) && !call(dtor, other) && !load<uint8_t>(engine, other) &&
          call(term, other) == inactive && !call(alloc_dtor, allocator) &&
          load<uint64_t>(engine, allocator) == vptr, "JSON destructor cleanup");
    engine.write(slots, original);
}

void np_manager_lifecycle(cpu::Engine& engine) {
    constexpr std::array<std::string_view, 13> expected{
        "3Zl8BePTh9Y", "GpLQDNKICac", "KfGZg2y73oM", "O80NrhUOPGY", "Oad3rvY-NJQ",
        "P6piso307SE", "S7QTn72PrDw", "VgYczPGB5ss", "XDncXQIJUSk", "rbknaUjpqWo", "qQJfO8HAiaY", "cRILAEvn+9M", "e-ZuhGEoeC4"};
    check(services::scoped_np_manager_nids == expected, "NP Manager export identity");
    const auto& [poll, create, reach, premium, signup, notify, remove, user, online, account, registration, remove_reach, state] = expected;
    constexpr uint32_t invalid = 0x80550003, offline = 0x80550006, missing = 0x80550014;
    constexpr uint32_t first = 0x20000001;
    constexpr uint64_t params = slots + 0xb00, result = params + 64;
    const auto original = load<std::array<uint8_t, 4096>>(engine, slots);
    services::ScopedNpManager manager, independent;
    auto call = [&](std::string_view nid, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0) {
        return manager.dispatch(nid, engine.memory(), {.rdi = a, .rsi = b, .rdx = c});
    };
    check(call(state, 1) == invalid && !call(state, 1, result) && !load<uint32_t>(engine, result), "NP offline state");
    check(call(registration) == invalid && call(registration, text) == 1 &&
          call(remove_reach) == 0x80550009, "offline callback slots");
    stops("unsupported_np_manager_call", [&] { call("unknown", text); });
    check(!call(poll) && call(reach, first, 1) == missing && call(create) == first &&
          independent.dispatch(reach, engine.memory(), {.rdi = first, .rsi = 1}) == missing &&
          call(reach, first, 1) == offline && call(reach, first, UINT32_MAX) == invalid &&
          call(reach, 0, 1) == invalid && call(remove, UINT32_MAX) == invalid,
          "NP Manager synchronous request isolation");
    constexpr uint64_t sentinel = 0xdeadbeef12345678ULL;
    engine.write(result, std::bit_cast<std::array<uint8_t, 8>>(sentinel));
    for (auto nid : {online, account})
        check(call(nid, 1, result) == offline && call(nid, UINT32_MAX, result) == invalid &&
              call(nid, 1) == invalid, "NP Manager offline identity");
    check(call(user, 1ULL << 32, result) == offline && call(user, 0, result) == invalid &&
          call(user, 1) == invalid, "NP Manager account width");

    using Premium = std::array<uint64_t, 7>;
    auto write = [&](Premium fields) {
        engine.write(params, std::bit_cast<std::array<uint8_t, 56>>(fields));
    };
    write({56, 1, 1});
    check(!call(notify, params) && call(premium, first, params, result) == offline &&
          call(premium, first, params) == invalid && call(premium, first + 1, params, result) == missing,
          "NP Manager premium lookup");
    write({56, 1, 1, 3});
    check(!call(notify, params) && call(premium, first, params, result) == invalid,
          "NP Manager notification properties");
    for (Premium bad : {Premium{56, UINT32_MAX, 1}, Premium{56, 1, 2}, Premium{56, 1, 1, 4},
                        Premium{56, 1, 1, 0, 0, 0, 1}}) {
        write(bad);
        check(call(notify, params) == invalid && call(premium, first, params, result) == invalid,
              "NP Manager malformed premium fields");
    }
    write({55, 1, 1});
    engine.write(slots + 4088, std::array<uint8_t, 8>{56});
    check(call(notify, params) == 0x80550011 && call(premium, first, params, result) == 0x80550011 &&
          call(notify, slots + 4088) == invalid && load<uint64_t>(engine, result) == sentinel,
          "NP Manager premium extent or modified offline result");
    check(call(signup, 1) == invalid && call(signup, 1, text) == invalid &&
          !call(signup, 1, result) && load<uint64_t>(engine, result) == (sentinel & ~0xffULL),
          "NP Manager signed-up bool width");
    for (uint32_t i = 1; i < 32; ++i) check(call(create) == first + i, "NP Manager request ID");
    check(call(create) == 0x80550013 && !call(remove, first + 31) &&
          call(remove, first + 31) == missing && call(reach, first + 31, 1) == missing &&
          call(create) == first + 31 && call(create) == 0x80550013, "NP Manager request slot reuse");
    engine.write(slots, original);
}

void game_update_lifecycle(cpu::Engine& engine) {
    constexpr std::array<std::string_view, 6> expected{
        "YJtKLttI9fM", "NSH-C-OmoNI", "UvcvKaFvupA", "LYVV9z8+owM", "bcCyjHN5sn0", "0g0+Oq9xcI0"};
    check(services::scoped_game_update_nids == expected, "GameUpdate export identity");
    const auto& [init, term, create, query, remove, latest] = expected;
    constexpr uint32_t first = 0x20000000, inactive = 0x80412801, invalid = 0x80412803,
                       bad_size = 0x80412804, missing = 0x80412805;
    constexpr uint64_t params = slots + 0xb00, result = params + 64;
    using Block = std::array<uint8_t, 48>;
    const auto original = load<std::array<uint8_t, 128>>(engine, params);
    services::ScopedGameUpdate updates, independent;
    auto call = [&](std::string_view nid, uint64_t id = 0, uint64_t p = 0, uint64_t out = 0) {
        return updates.dispatch(nid, engine.memory(), {.rdi = id, .rsi = p, .rdx = out});
    };
    Block input{48}, reply{48};
    std::fill(reply.begin() + 10, reply.end(), 0xa5);
    reply[8] = reply[9] = 1;
    engine.write(params, input);
    engine.write(result, reply);
    check(call(term) == inactive && call(create) == inactive && call(remove, first) == inactive &&
          call(query, 0) == missing && call(query, UINT32_MAX) == missing &&
          call(query, first) == invalid && call(query, first, params, result) == inactive,
          "GameUpdate request validation order");
    check(!call(init) && call(init) == 0x80412802 && call(create) == first &&
          independent.dispatch(create, engine.memory(), {}) == inactive, "GameUpdate session state");
    auto no_update = reply;
    no_update[8] = 0;
    check(call(latest) == invalid && !call(latest, 0, params, result) &&
          load<Block>(engine, result) == no_update, "GameUpdate offline add-on query");
    engine.write(result, reply);
    stops("unsupported_game_update_call", [&] { call("d1CNGEOaK28", first); });
    check(call(query, first, params) == invalid && call(query, first, slots + 4088, result) == invalid &&
          call(query, first, params, slots + 4088) == invalid, "GameUpdate incomplete buffers");
    for (size_t offset : {0u, 8u, 47u}) {
        auto bad = input;
        bad[offset] = 1;
        engine.write(params, bad);
        check(call(query, first, params, result) == (offset ? invalid : bad_size),
              "GameUpdate size, option or reserved bytes");
    }
    engine.write(params, input);
    check(load<Block>(engine, result) == reply, "GameUpdate rejected check mutated result");
    reply[0] = 47;
    engine.write(result, reply);
    check(call(query, first, params, result) == bad_size && load<Block>(engine, result) == reply,
          "GameUpdate malformed result size");
    reply[0] = 48;
    engine.write(result, reply);
    reply[8] = reply[9] = 0;
    check(!call(query, first, params, result) && load<Block>(engine, result) == reply &&
          load<Block>(engine, params) == input, "GameUpdate only clears the two found flags");
    for (uint32_t i = 1; i < 8; ++i) check(call(create) == first + i, "GameUpdate request ID");
    check(call(create) == 0x80412806 && !call(remove, first) && call(remove, first) == missing &&
          call(create) == first + 8 && call(query, first, params, result) == missing,
          "GameUpdate stale ID after slot reuse");
    check(!call(term) && !call(init) && call(remove, first + 8) == missing &&
          call(create) == first + 9 && !call(term), "GameUpdate termination invalidates requests");
    engine.write(params, original);
}

void trophy_lifecycle(cpu::Engine& engine) {
    constexpr std::array<std::string_view, 7> expected{
        "Bagshr7OQ6Q", "Gz1rmUZpROM", "bIDov3wBu5Q", "d8P11CI40KE",
        "sUXGfNMalIo", "sysY2FHYff4", "wVqxM58sIKs"};
    check(services::scoped_trophy_nids == expected, "Trophy2 export identity");
    const auto& [context, handle, reg, free_handle, subscribe, free_context, unsubscribe] = expected;
    services::ScopedTrophy trophy, independent;
    auto call = [&](std::string_view nid, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0) {
        return trophy.dispatch(nid, engine.memory(), {.rdi = a, .rsi = b, .rdx = c, .rcx = d});
    };
    constexpr uint64_t out = slots + 4096 - 16;
    using Words = std::array<uint32_t, 4>;
    const auto original = load<std::array<uint8_t, 16>>(engine, out);
    constexpr Words poison{UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};
    engine.write(out, std::bit_cast<std::array<uint8_t, 16>>(poison));
    for (auto nid : {context, handle}) {
        for (auto address : std::array<uint64_t, 4>{0, text, out + 13, UINT64_MAX - 1})
            stops("invalid_trophy_memory", [&] { call(nid, address); });
    }
    check(load<Words>(engine, out) == poison, "Trophy2 failed output modified guest memory");
    check(!call(context, out, 1, 5, 7) && !call(handle, out + 12) &&
          load<Words>(engine, out) == Words{1, UINT32_MAX, UINT32_MAX, 1},
          "Trophy2 initial IDs or output width");
    check(!call(reg, 1, 1) && !call(free_handle, 1) && !call(free_context, 1) &&
          !call(reg, 1, UINT32_MAX, 1) && !call(free_context, 1), "Trophy2 offline registration");
    check(!call(context, out + 4, 2, 6) && !call(handle, out + 8) &&
          load<Words>(engine, out) == Words{1, 2, 1, 1}, "Trophy2 sequential contexts and fixed handle");
    check(!independent.dispatch(context, engine.memory(), {.rdi = out + 4, .rsi = 2}) &&
          load<uint32_t>(engine, out + 4) == 1, "Trophy2 session isolation");
    check(!call(subscribe) && !call(subscribe, text, token) && !call(unsubscribe) &&
          !engine.began_execution(), "Trophy2 offline callbacks");
    stops("unsupported_trophy_call", [&] { call("4IzqhhUQ3nk"); }); // GetGameInfo
    engine.write(out, original);
}

void pad_lifecycle(cpu::Engine& engine) {
    constexpr std::array<std::string_view, 5> expected{
        "6ncge5+l5Qs", "YndgXqQVV7c", "rIZnR6eSpvk", "2JgFB2n9oUM", "W2G-yoyMF5U"};
    check(services::scoped_pad_nids == expected, "Pad export identity");
    const auto& [close_pad, state, orient, trigger, mode] = expected;
    constexpr uint32_t invalid = 0x80920001, bad_handle = 0x80920003, inactive = 0x80920005;
    constexpr uint64_t user = 0x10000000, out = slots + 4096 - 120;
    services::ScopedPad controller;
    auto call = [&](std::string_view nid, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0) {
        return controller.dispatch(nid, engine.memory(), {.rdi = a, .rsi = b, .rdx = c});
    };
    using Sample = std::array<uint8_t, 120>;
    const auto original = load<Sample>(engine, out);
    Sample neutral{};
    std::fill_n(neutral.begin() + 4, 4, 128);
    neutral[26] = neutral[34] = 0x80;
    neutral[27] = neutral[35] = 0x3f; // orientation W and acceleration Y are 1.0f
    check(call(state, 1, out) == inactive && load<Sample>(engine, out) == neutral &&
          call(mode, 1, 1) == inactive, "Pad inactive state");
    stops("pad_not_initialized", [&] { call(services::pad_open_nid, user); });
    check(!call(services::pad_init_nid) && call(close_pad, 1) == bad_handle, "Pad initial handle");
    check(!call(services::pad_init_nid) && call(close_pad, 1) == bad_handle, "Pad repeated init");
    stops("unsupported_pad_configuration", [&] { call(services::pad_open_nid, 1); });
    stops("unsupported_pad_configuration", [&] { call(services::pad_open_nid, 1, 2); });
    stops("unsupported_pad_configuration", [&] { call(services::pad_open_nid, user, 3); });
    check(call(services::pad_open_nid, user) == 1, "Pad virtual user");
    check(call(services::pad_open_nid, user) == 0x80920004, "Pad duplicate open");
    check(call(state, 2, out) == bad_handle && load<Sample>(engine, out) == neutral &&
          call(state, 1, out + 1) == invalid && call(state, 1, text) == invalid &&
          load<Sample>(engine, out) == neutral, "Pad default state and checked copy");
    neutral[76] = neutral[104] = 1;
    check(!call(state, 1, out) && load<Sample>(engine, out) == neutral, "Pad connected state");
    // Primary operations retain the existing offline Pad ABI, including the record count.
    services::Pad reference;
    reference.initialize();
    reference.open(1, 0, 0, 0);
    reference.read(engine.memory(), 1, out, 1);
    const auto sample = load<Sample>(engine, out);
    engine.write(out, Sample{});
    check(call(services::pad_read_nid, 1, out, 64) == 1 && load<Sample>(engine, out) == sample,
          "Pad read sample");
    stops("unsupported_pad_count", [&] { call(services::pad_read_nid, 1, out, 65); });
    reference.controller_information(engine.memory(), 1, out);
    const auto info = load<std::array<uint8_t, 28>>(engine, out);
    engine.write(out, Sample{});
    check(!call(services::pad_controller_information_nid, 1, out) &&
          load<std::array<uint8_t, 28>>(engine, out) == info, "Pad controller information");
    check(!call(services::pad_set_light_bar_nid, 1, out + 117) &&
          !call(services::pad_reset_light_bar_nid, 1) &&
          !call(services::pad_set_vibration_nid, 1, out + 118), "Pad virtual outputs");
    stops("pad_parameter_unreadable", [&] { call(services::pad_set_vibration_nid, 1, out + 119); });
    auto effect = [&](uint32_t mask, uint32_t left, uint32_t right) {
        std::array<uint32_t, 30> words{mask};
        words[2] = left;
        words[16] = right;
        engine.write(out, std::bit_cast<Sample>(words));
        return call(trigger, 1, out);
    };
    check(call(trigger, 2) == bad_handle && call(trigger, 1, out + 1) == invalid &&
          !effect(3, 6, 6) && !effect(1, 1, 7) && !effect(2, 7, 1) &&
          effect(3, 7, 0) == invalid && effect(3, 0, 256) == invalid && effect(4, 0, 0) == invalid,
          "Pad trigger mask and mode widths");
    check(call(mode, 2, 0) == invalid && call(mode, 2, 6) == bad_handle &&
          !call(mode, 1, 1) && !call(mode, 1, 5) && call(mode, 1, 6) == invalid &&
          call(orient, 2) == bad_handle && !call(orient, 1), "Pad vibration and orientation");
    check(!call(close_pad, 1) && !call(close_pad, 1) && !call(orient, 1) &&
          !call(services::pad_init_nid) && call(services::pad_open_nid, user) == 1, "Pad known handle and reopen");
    stops("unsupported_pad_call", [&] { call("306mCg0ibh8"); });
    engine.write(out, original);
}

void diagnostic_format(cpu::Engine& engine) {
    static_assert(std::string_view(services::scoped_vsnprintf_nid) == "Q2V+iqvjgC0");
    constexpr uint64_t dst = slots + 0xb00, fmt = dst + 96, label = fmt + 96;
    constexpr uint64_t cursor = label + 32, save = cursor + 32, spill = save + 176;
    struct Cursor { uint32_t gp, fp; uint64_t overflow, registers; };
    static_assert(sizeof(Cursor) == 24);
    const auto original = load<std::array<uint8_t, 512>>(engine, dst);
    auto store = [&](uint64_t address, auto value) {
        engine.write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    auto format = [&](const char* value) {
        engine.write(fmt, {reinterpret_cast<const uint8_t*>(value), std::strlen(value) + 1});
    };
    auto call = [&](uint64_t address, uint64_t capacity, uint64_t pattern, uint64_t args) {
        return services::scoped_vsnprintf(engine.memory(),
            {.rdi = address, .rsi = capacity, .rdx = pattern, .rcx = args});
    };
    // Two GP slots remain. The integer and precision/string pair spill,
    // but the floating point argument still comes from the XMM save area.
    constexpr Cursor initial{32, 48, spill, save};
    store(cursor, initial);
    store(label, std::to_array("worker"));
    store(save + 32, std::array<uint64_t, 2>{label, 0x12345678000000abULL});
    store(save + 48, 1.25);
    store(spill, std::array<uint64_t, 3>{UINT32_MAX, 3, label});
    format("[%s] code=%08X rc=%d %.2f ms %.*s 100%%");
    constexpr std::string_view line = "[worker] code=000000AB rc=-1 1.25 ms wor 100%";
    using Buffer = std::array<uint8_t, 96>;
    Buffer poison;
    poison.fill(0xa5);
    const auto arguments = load<std::array<uint8_t, 232>>(engine, cursor);
    for (size_t capacity : std::array<size_t, 5>{0, 1, 12, line.size(), line.size() + 1}) {
        engine.write(dst, poison);
        check(call(capacity ? dst : 0, capacity, fmt, cursor) == line.size(),
              "vsnprintf would-write count");
        auto expected = poison;
        if (capacity) {
            std::copy_n(line.begin(), capacity - 1, expected.begin());
            expected[capacity - 1] = 0;
        }
        check(load<Buffer>(engine, dst) == expected &&
              load<std::array<uint8_t, 232>>(engine, cursor) == arguments,
              "vsnprintf truncation or guest va_list mutation");
    }
    format("%llu %.1f");
    store(cursor, Cursor{48, 176, spill, 0});
    store(spill, std::array<uint64_t, 2>{1ULL << 32, std::bit_cast<uint64_t>(2.5)});
    check(call(dst, 96, fmt, cursor) == 14 &&
          load<std::array<char, 15>>(engine, dst) == std::to_array("4294967296 2.5"),
          "vsnprintf overflow-only arguments");
    constexpr auto tail = slots + 4096 - 3;
    const auto saved_tail = load<std::array<uint8_t, 3>>(engine, tail);
    engine.write(tail, std::array<uint8_t, 3>{'a', 'b', 'c'});
    store(cursor, initial);
    store(save + 32, tail);
    format("%.3s");
    check(call(dst, 4, fmt, cursor) == 3 && load<std::array<char, 4>>(engine, dst) == std::to_array("abc"),
          "vsnprintf bounded string at mapping end");
    engine.write(dst, poison);
    auto reject = [&](std::string_view reason) {
        stops(reason, [&] { call(dst, 96, fmt, cursor); });
        check(load<Buffer>(engine, dst) == poison, "vsnprintf partial output");
    };
    format("%.4s");
    reject("fallback_format_read_denied");
    store(save + 32, label);
    format("%4096d");
    check(call(0, 0, fmt, cursor) == 4096, "vsnprintf exact cap");
    format("%4096d!");
    reject("fallback_format_limit");
    format("%s");
    stops("snprintf_overlap", [&] { call(label, 8, fmt, cursor); });
    check(load<std::array<char, 7>>(engine, label) == std::to_array("worker"), "overlap changed source");
    store(label, std::array<uint16_t, 4>{'A', 0xd83d, 0xde00, 0});
    store(save + 40, uint64_t{0xabcdef});
    format("%.4ls %p");
    check(call(dst, 96, fmt, cursor) == 8 &&
          load<std::array<char, 9>>(engine, dst) == std::to_array("A abcdef"), "split UTF-8 or pointer");
    format("%.5ls");
    check(call(dst, 96, fmt, cursor) == 5 &&
          load<std::array<uint8_t, 6>>(engine, dst) == std::array<uint8_t, 6>{'A', 0xf0, 0x9f, 0x98, 0x80, 0},
          "UTF-16 surrogate conversion");
    engine.write(dst, poison);
    store(label, std::to_array("worker"));
    format("prefix %s%n");
    reject("unsupported_vsnprintf_format");
    format("%s");
    store(cursor, Cursor{33, 48, spill, save});
    reject("invalid_format_cursor");
    store(cursor, Cursor{32, 48, spill, UINT64_MAX});
    reject("fallback_format_read_denied");
    store(cursor, Cursor{48, 48, slots + 4092, save});
    reject("fallback_format_read_denied");
    store(cursor, initial);
    store(save + 32, UINT64_MAX);
    reject("fallback_format_read_denied");
    format("%.1f");
    store(cursor, Cursor{32, 49, spill, save});
    reject("invalid_format_fp_cursor");
    store(cursor, initial);
    stops("fallback_format_read_denied", [&] { call(dst, 96, fmt, slots + 4080); });
    stops("fallback_format_read_denied", [&] { call(dst, 96, UINT64_MAX, cursor); });
    format("message");
    for (auto address : std::array<uint64_t, 4>{0, text, slots + 4092, UINT64_MAX - 1})
        stops("fallback_format_write_denied", [&] { call(address, 8, fmt, cursor); });
    check(load<Buffer>(engine, dst) == poison &&
          load<std::array<uint8_t, 3>>(engine, tail) == std::array<uint8_t, 3>{'a', 'b', 'c'},
          "vsnprintf failure changed destination");
    engine.write(tail, saved_tail);
    engine.write(dst, original);
}

void scoped_module_counts() {
    using Modules = services::ScopedModules;
    constexpr std::array<uint64_t, 29> ids{
        0x06, 0x0b, 0x1a, 0x1b, 0x81, 0x84, 0x88, 0x95, 0x96, 0xa0, 0xa5,
        0xa6, 0xa8, 0xa9, 0xab, 0xac, 0xba, 0xc7, 0xcf, 0xd3, 0xe4, 0xee,
        0x10b, 0x10d, 0x110, 0x112, 0x113, 0x125, 0x137};
    static_assert(Modules::supports(0x112) && !Modules::supports(0x100000112ULL));
    constexpr uint32_t unloaded = 0x805a1001;
    Modules modules, independent;
    auto reject = [&](uint64_t id) {
        check(!Modules::supports(id), "unexpected scoped module");
        stops("unsupported_sysmodule_id", [&] { modules.load(id); });
        stops("unsupported_sysmodule_id", [&] { modules.unload(id); });
        stops("unsupported_sysmodule_id", [&] { modules.loaded(id); });
    };
    for (auto id : ids) {
        check(Modules::supports(id) && !modules.loaded(id) && modules.unload(id) == unloaded,
              "scoped module initial state");
        check(!modules.load(id) && !modules.load(id) && modules.loaded(id) && !independent.loaded(id),
              "scoped module session isolation");
        reject(id | 0x10000);
        reject(id | 0x80000000);
        reject(id | 0x100000000ULL);
    }
    // Dedicated providers own AppContent, PlayGo, GameUpdate, UDS, Share and NP loads.
    for (auto id : {0xb4u, 0x83u, 0xccu, 0x105u, 0x10fu}) reject(id);
    for (auto id : services::scoped_np_modules) reject(id);
    reject(0);
    reject(UINT64_MAX);
    for (auto id : ids)
        check(!modules.unload(id) && modules.loaded(id) && !modules.unload(id) &&
              !modules.loaded(id) && modules.unload(id) == unloaded,
              "scoped module unbalanced reference count");

    // Distinct counts make an accidental alias with another module observable.
    for (std::size_t i = 0; i < ids.size(); ++i)
        for (std::size_t n = 0; n <= i; ++n)
            check(!modules.load(ids[i]), "scoped module checkpoint setup");
    Modules restored;
    auto save = [&](const auto&... fields) {
        auto load = [&](auto&... outputs) { ((outputs = fields), ...); };
        restored.checkpoint(load);
    };
    modules.checkpoint(save);
    for (std::size_t i = 0; i < ids.size(); ++i) {
        for (std::size_t n = 0; n <= i; ++n)
            check(restored.loaded(ids[i]) && !restored.unload(ids[i]), "missing module reference");
        check(!restored.loaded(ids[i]) && restored.unload(ids[i]) == unloaded &&
              modules.loaded(ids[i]), "scoped module checkpoint counts");
    }
}

void optional_lifecycle() {
    auto engine = cpu::unicorn();
    engine->map(slots, 8192, 6);
    constexpr uint64_t end = slots + 8192, params = end - 40;
    services::ScopedOptional service, independent;
    auto call = [&](std::string_view nid, uint64_t arg = 0) {
        return service.dispatch(nid, engine->memory(), {.rdi = arg});
    };
    auto voice = [&](uint64_t size, uint64_t type) {
        return service.dispatch("U8IfNl6-Css", engine->memory(), {.rdi = slots, .rsi = size, .rdx = type});
    };
    check(call("ATRGkmbolVM") == 0x804e0901 && call("U8IfNl6-Css") == 0x804e0902 &&
          voice(0x40000, 0) == 0x804e0902 && voice(1, 0x20000000) == 0x804e0902 &&
          !voice(0x40000, 0x20000000) && voice(0, 0) == 0x804e0905, "voice init");
    service.reset(0x1b);
    check(!voice(0x40000, 0x10000000) && !call("ATRGkmbolVM"), "voice teardown");
    constexpr std::array<std::string_view, 4> streaming{
        "kvYEw2lBndk", "9yK6Fk8mKOQ", "OIIm19xu+NM", "lK8dLBNp9OE"};
    constexpr std::array<std::string_view, 2> signaling{"ysmw6J-P8Ak", "CqJuNXo5yiM"};
    constexpr std::string_view dialog = "I88KChlynSs";
    check(services::scoped_stream_nids == streaming && services::scoped_signaling_nids == signaling &&
          services::scoped_error_nids == std::array{dialog}, "optional export identity");
    const auto& [start, stop, program, status] = streaming;
    const auto& [signal_init, signal_term] = signaling;
    constexpr uint32_t invalid = 0x80a00002, inactive = 0x80a00004;
    check(call(stop) == inactive && call(program) == inactive && call(status) == inactive &&
          call(start, 0x100004000ULL) == invalid && !call(start, 0x4000) &&
          call(start) == invalid && call(start, 0x4000) == 0x80a00003, "streaming initialization");
    using Image = std::array<uint8_t, 8192>;
    Image expected;
    expected.fill(0xa5);
    engine->write(slots, expected);
    check(call(program) == invalid && call(status) == invalid &&
          call(program, end - 0x134c + 1) == invalid && call(status, end - 71) == invalid &&
          load<Image>(*engine, slots) == expected, "streaming partial write");
    std::fill_n(expected.begin() + 8, 0x134c, 0);
    check(!call(program, slots + 8) && load<Image>(*engine, slots) == expected,
          "streaming program info extent");
    std::fill_n(expected.begin() + 0x1400, 4, 0xff);
    std::fill_n(expected.begin() + 0x1404, 68, 0);
    check(!call(status, slots + 0x1400) && load<Image>(*engine, slots) == expected,
          "streaming offline user and status extent");

    using Init = std::array<uint64_t, 5>;
    engine->write(params, std::bit_cast<std::array<uint8_t, 40>>(Init{1, 0, 1}));
    check(call(signal_term) == 0x80553301 && call(signal_init) == 0x80553303 &&
          call(signal_init, params) == 0x80553303 && call(signal_init, params + 1) == 0x80553303,
          "signaling requires a complete parameter and nonzero pool size");
    constexpr Init valid{0, 1ULL << 32};
    engine->write(params, std::bit_cast<std::array<uint8_t, 40>>(valid));
    check(!call(signal_init, params) && call(signal_init) == 0x80553302 &&
          load<Init>(*engine, params) == valid, "signaling full-width pool size");
    check(!call(dialog) && call(dialog) == 0x80ed0002 &&
          !independent.dispatch(dialog, engine->memory(), {}), "error dialog session isolation");
    stops("unsupported_optional_call", [&] { call("unknown"); });
    service.reset(0x81);
    check(call(stop) == inactive && call(signal_init) == 0x80553302 && call(dialog) == 0x80ed0002 &&
          !call(start, 0x4000), "streaming reset isolation");
    service.reset(0x112);
    check(call(signal_term) == 0x80553301 && !call(signal_init, params) && call(dialog) == 0x80ed0002,
          "signaling reset isolation");
    service.reset(0xac);
    check(!call(dialog) && !call(stop) && call(stop) == inactive &&
          !call(signal_term) && call(signal_term) == 0x80553301, "optional termination and reset");
    check(!engine->began_execution(), "optional service executed guest code");
}

loader::Plan make_plan() {
    using namespace loader;
    Plan plan;
    auto& image = plan.modules.emplace_back();
    image.name = "generated";
    auto& m = image.module;
    m.entry = text;
    m.segments = {{0, text, 4096, 4096, 5}, {4096, slots, 0, 4096, 6}};
    m.symbols.emplace_back();
    for (const auto& call : scoped_calls) {
        auto& b = plan.bindings.emplace_back();
        b.module = image.name;
        b.symbol = std::string(call.nid) + (call.dependency == "libc.prx" ? "#a#B" : "#+#-");
        b.symbol_index = static_cast<uint32_t>(m.symbols.size());
        b.type = b.symbol_index % 2 ? 1 : 6;
        b.target = b.offset = slots + 8 * (b.symbol_index - 1);
        b.required = {std::string(call.dependency), 0x209, call.dependency == "libScePlayGo.prx" ? "256/1" : "257/1", SymbolKind::function, b.symbol};
        b.selected = Provider{b.required, ProviderSource::runtime, call.pc};
        b.decision = BindingDecision::bound;
        b.value = call.pc;
        m.symbols.push_back({b.symbol, 0, 0, 0, 0x12, 0});
        m.relocations.push_back({b.offset, 0, b.type, b.symbol_index, false});
        ++m.relocation_counts[b.type];
    }
    return plan;
}
}

int main() try {
    comparison_progress();
    scoped_module_counts();
    optional_lifecycle();
    // Only an absent function on a qualified pair can receive a fallback.
    using namespace loader;
    LinkOptions options;
    options.native_dependencies.push_back({"libc.prx", "libc", "libc", 0x101, 1, 0x209,
        NativeStartup::stateless, {{"DfivPArhucg", SymbolKind::function, 0x1234},
                                   {"Ovb2dSJOAuE", SymbolKind::data, 0x5678}}});
    auto& dep = options.native_dependencies.front();
    offer_missing_calls(options);
    check(dep.exports.size() == 2, "default catalog changed");
    options.scoped_native = true;
    auto excluded = [&](auto mutate) {
        auto copy = options;
        mutate(copy.native_dependencies.front());
        offer_missing_calls(copy);
        check(copy.native_dependencies.front().exports.size() == 2, "unqualified fallback");
    };
    excluded([](auto& d) { d.library = "libScePosix"; });
    excluded([](auto& d) { d.module = "other"; });
    excluded([](auto& d) { ++d.abi; });
    excluded([](auto& d) { ++d.module_bits; });
    excluded([](auto& d) { ++d.library_bits; });
    excluded([](auto& d) { d.startup = NativeStartup::offline_lazy; });
    offer_missing_calls(options);
    offer_missing_calls(options);
    check(dep.exports.size() == services::fallback_libc_nids.size() + services::fallback_math_nids.size() + services::fallback_stdio_nids.size() + locale_nids.size() + services::scoped_position_nids.size() +
              services::scoped_console_nids.size() + services::scoped_numbers_nids.size() + services::scoped_split_nids.size() +
              services::scoped_math_nids.size() + services::scoped_atomic_nids.size() +
              services::scoped_time_nids.size() + services::scoped_integer_nids.size() + scoped_double_nids.size() + 5 &&
          std::ranges::count(dep.exports, scoped_setjmp_nid, &NativeExport::nid) == 1 &&
          dep.exports[0].address == 0x1234 && dep.exports[1].address == 0x5678 &&
          dep.exports[1].kind == SymbolKind::data, "primary binding replaced");
    const auto nearby = std::ranges::find(dep.exports, "c+4r-T-tEIc", &NativeExport::nid);
    check(nearby != dep.exports.end() && nearby->kind == SymbolKind::function && nearby->address,
          "missing nearbyintf function");
    for (auto nid : services::fallback_math_nids)
        check(std::isfinite(services::fallback_math(nid, 1.f)), "scalar offer");
    check(services::fallback_math("RQXLbdT2lc4", 1.f) == 0.f &&
          services::fallback_math("Q+xU11-h0xQ", 9.f) == 3.f, "scalar result");
    stops("unsupported_float_math_arguments", [] { services::fallback_math("Q+xU11-h0xQ", -1.f); });
    stops("unsupported_float_math_arguments", [] { services::fallback_math("ZE6RNL+eLbk", INFINITY); });
    stops("unsupported_float_math_result", [] { services::fallback_math("8zsu04XNsZ4", 1000.f); });
    const auto actual = provider_catalog(session_providers(nullptr));
    // Each library has its own ABI. A matching name alone cannot
    // authorize a different module, version, startup policy or error ABI.
    auto core_offer = [&](NativeDependency prototype, std::string_view nid, bool batch = false) {
        auto offered = [&](auto mutate) {
            LinkOptions catalog;
            catalog.scoped_native = true;
            catalog.native_dependencies.push_back(prototype);
            mutate(catalog.native_dependencies.front());
            if (batch) ScopedBatches::offer(catalog);
            else {
                offer_session_services(catalog, nullptr);
                offer_extensions(catalog);
            }
            auto& exports = catalog.native_dependencies.front().exports;
            return std::ranges::count(exports, nid, &NativeExport::nid);
        };
        check(offered([](auto&) {}) == 1, "missing core offer");
        check(!offered([](auto& d) { ++d.abi; }) &&
              !offered([](auto& d) { ++d.module_bits; }) &&
              !offered([](auto& d) { ++d.library_bits; }) &&
              !offered([](auto& d) { d.module = "other"; }) &&
              !offered([](auto& d) { d.library = "libkernel_unity"; }) &&
              !offered([&](auto& d) {
                  if (batch || std::ranges::count(web_modules, d.dependency)) d.startup = NativeStartup::offline_unused;
                  else d.startup = d.startup == NativeStartup::stateless ? NativeStartup::offline_lazy : NativeStartup::stateless;
              }), "unqualified core offer");
    };
    core_offer({"libc.prx", "libc", "libc", 0x101, 1, 0x209, NativeStartup::stateless, {}},
               services::udivti3_nid);
    for (auto nid : {"-hn1tcVHq5Q", "W6SiVSiCDtI", "mfHdJTIvhuo", "k04jLXu3+Ic", "sMko2YZqDNQ", "MTnuKt7HiN0"})
        core_offer({"libc.prx", "libc", "libc", 0x101, 1, 0x209, NativeStartup::stateless, {}}, nid);
    for (auto nid : {"vkuuLfhnSZI", "lX+4FNUklF0"})
        core_offer({"libc.prx", "libc", "libc", 0x101, 1, 0x209, NativeStartup::stateless, {}}, nid);
    for (auto nid : {services::worker_nids.back(), services::assert_failure.nid, services::cpp_error.nid})
        core_offer({"libc.prx", "libc", "libc", 0x101, 1, 0x209, NativeStartup::stateless, {}}, nid);
    core_offer({"libkernel.prx", "libkernel", "libkernel", 0x101, 1, 0x209, NativeStartup::stateless, {}},
               services::scoped_clock_gettime_nid);
    core_offer({"libkernel.prx", "libkernel", "libkernel", 0x101, 1, 0x209, NativeStartup::stateless, {}},
               services::network_posix_nids[2]);
    core_offer({"libkernel.prx", "libkernel", "libkernel", 0x101, 1, 0x209, NativeStartup::stateless, {}},
               "NH6xARDOVv8");
    core_offer({"libkernel.prx", "libkernel", "libkernel", 0x101, 1, 0x209, NativeStartup::stateless, {}},
               "04AjkP0jO9U");
    core_offer({"libkernel.prx", "libkernel", "libScePosix", 0x101, 1, 0x209, NativeStartup::stateless, {}},
               services::posix_io_nids[1]);
    core_offer({"libSceSystemService.prx", "libSceSystemService", "libSceSystemService", 0x101, 1, 0x209, NativeStartup::stateless, {}},
               services::scoped_platform_nids[0]);
    core_offer({"libSceVideoOut.prx", "libSceVideoOut", "libSceVideoOut", 0x101, 1, 0x209, NativeStartup::stateless, {}},
               scoped_video_extra_nids[2]);
    core_offer({"libScePad.prx", "libScePad", "libScePad", 0x101, 1, 0x209, NativeStartup::stateless, {}},
               services::scoped_pad_extra_nids[0]);
    core_offer({"libSceAudioOut.prx", "libSceAudioOut", "libSceAudioOut", 0x101, 1, 0x209, NativeStartup::stateless, {}},
               services::scoped_audio_nids.back());
    core_offer({"libSceAudioIn.prx", "libSceAudioIn", "libSceAudioIn", 0x101, 1, 0x209, NativeStartup::offline_lazy, {}},
               services::audio_in_nids.back());
    auto offline_offer = [&](std::string lib, std::string_view nid, uint16_t version = 0x101) {
        core_offer({lib + ".prx", lib, lib, version, 1, 0x209, NativeStartup::offline_lazy, {}}, nid);
    };
    for (auto nid : multi_submit_nids)
        core_offer({"libSceAgcDriver.prx", "libSceAgcDriver", "libSceAgcDriver", 0x101, 1, 0x209,
                    NativeStartup::stateless, {}}, nid);
    for (auto nid : services::agc_state_nids)
        core_offer({"libSceAgc.prx", "libSceAgc", "libSceAgc", 0x101, 1, 0x209,
                    NativeStartup::stateless, {}}, nid);
    offline_offer("libSceNet", services::scoped_net_extra_nids.back());
    offline_offer("libSceNet", services::scoped_resolver_nids[4]);
    offline_offer("libSceSsl", services::scoped_ssl_nids.front(), 0x201);
    for (auto nid : services::scoped_http_response_nids) offline_offer("libSceHttp", nid);
    offline_offer("libSceHttp2", services::scoped_http2_nids.front());
    offline_offer("libSceRudp", services::scoped_rudp_nids.front());
    offline_offer("libSceNetCtl", services::network_ctl_nids.back());
    offline_offer("libSceNpAuth", services::media_auth_nids.back());
    offline_offer("libSceNpCommerce", services::guest_commerce_nids.back());
    offline_offer("libSceGameUpdate", services::scoped_game_update_nids.back());
    offline_offer("libSceNpSessionSignaling", services::scoped_signaling_plugin_nids.front());
    offline_offer("libSceNpTrophy2", services::scoped_plugin_trophy_nids.back());
    core_offer({"libSceJson2.prx", "libSceJson", "libSceJson2", 0x101, 1, 0x209, NativeStartup::offline_lazy, {}},
               services::json_value_nids.back());
    core_offer({"libSceNpUniversalDataSystem.prx", "libSceNpUniversalDataSystem", "libSceNpUniversalDataSystem",
                0x101, 1, 0x209, NativeStartup::stateless, {}}, services::scoped_plugin_uds_nids.back());
    core_offer({"libSceNpUtility.prx", "libSceNpUtility", "libSceNpUtility", 0x101, 1, 0x209,
                NativeStartup::offline_lazy, {}}, services::scoped_bandwidth_nids.front(), true);
    core_offer({"libSceNpEntitlementAccess.prx", "libSceNpEntitlementAccess", "libSceNpEntitlementAccess",
                0x101, 1, 0x209, NativeStartup::offline_lazy, {}}, services::scoped_entitlement_nids.front(), true);
    offline_offer("libSceNpManager", services::scoped_np_manager_nids.back());
    for (auto nid : std::span(services::scoped_signaling_extra_nids).last<2>())
        offline_offer("libSceNpSessionSignaling", nid);
    offline_offer("libSceNpWebApi2", services::media_web_nids.back());
    offline_offer("libSceVrSetupDialog", services::guest_vr_setup_nids.front());
    offline_offer("libSceWebBrowserDialog", services::browser_cookie_nids.front());
    offline_offer("libScePlayerInvitationDialog", services::guest_invitation_nids.back());
    offline_offer("libSceErrorDialog", services::scoped_error_extra_nids.back());
    core_offer({"libSceSigninDialog.prx", "libSceSigninDialog", "libSceSigninDialog", 0x101, 1, 0x209, NativeStartup::offline_lazy, {}},
               services::Batch5::signin_result_nid, true);
    core_offer({"libSceSaveData.native.prx", "libSceSaveData_native", "libSceSaveData_native", 0x101, 1, 0x209, NativeStartup::stateless, {}},
               services::scoped_save_plugin_nids.front());
    core_offer({"libSceSaveDataDialog.native.prx", "libSceSaveDataDialog", "libSceSaveDataDialog.native", 0x101, 1, 0x209, NativeStartup::stateless, {}},
               services::scoped_save_dialog_extra_nids.front());
    core_offer({"libSceMsgDialog.native.prx", "libSceMsgDialog", "libSceMsgDialog.native", 0x101, 1, 0x209, NativeStartup::stateless, {}},
               services::scoped_msg_extra_nids.front());
    core_offer({"libSceAjm.native.prx", "libSceAjm", "libSceAjm", 0x101, 1, 0x209, NativeStartup::offline_lazy, {}},
               services::scoped_ajm_nids.back());
    core_offer({"libSceAvPlayer.native.prx", "libSceAvPlayer", "libSceAvPlayer", 0x100, 1, 0x209, NativeStartup::offline_lazy, {}},
               services::scoped_av_nids.back());
    core_offer({"libSceAppContent.prx", "libSceAppContentUtil", "libSceAppContent", 0x101, 1, 0x209, NativeStartup::stateless, {}},
               services::Batch5::format_nid, true);
    core_offer({"libSceSaveData.native.prx", "libSceSaveData_native", "libSceSaveData_native", 0x101, 1, 0x209, NativeStartup::stateless, {}},
               services::Batch5::sync_nid, true);
    core_offer({"libSceIme.prx", "libSceIme", "libSceIme", 0x101, 1, 0x209, NativeStartup::offline_lazy, {}},
               services::scoped_keyboard_nids[1], true);
    core_offer({"libSceRemoteplay.prx", "libSceRemoteplay", "libSceRemoteplay", 0x101, 1, 0x209, NativeStartup::offline_lazy, {}},
               services::scoped_remoteplay_nids[0], true);
    {
        const auto dep = std::ranges::find_if(actual.native_dependencies, [](const auto& item) {
            return item.library == "libkernel" && item.dependency == "libkernel.prx";
        });
        check(dep != actual.native_dependencies.end(), "kernel aliases unavailable");
        std::set<uint64_t> locations;
        auto check_trap = [&](std::string_view nid) {
            const auto it = std::ranges::find(dep->exports, nid, &NativeExport::nid);
            check(it != dep->exports.end() && it->address && locations.insert(it->address).second,
                  "missing or overlapping pthread trap");
        };
        for (const auto& alias : services::scoped_posix::aliases) {
            check_trap(alias.kernel);
            check(services::scoped_posix::operation(alias.kernel) == alias.posix, "kernel pthread alias");
        }
        check_trap(scoped_usleep_nid);
        check_trap(services::network_posix_nids[2]);
        check(std::ranges::none_of(dep->exports, [](const auto& e) {
            return e.nid == services::network_posix_nids[0];
        }), "unrelated POSIX export on kernel");
        const auto posix = std::ranges::find(actual.native_dependencies, "libScePosix", &NativeDependency::library);
        check(posix != actual.native_dependencies.end() && posix->dependency == "libkernel.prx", "POSIX worker library");
        const auto unity = std::ranges::find(actual.native_dependencies, "libkernel_unity", &NativeDependency::library);
        check(unity != actual.native_dependencies.end() && unity->dependency == "libkernel.prx" &&
              unity->module == "libkernel" && unity->abi == 0x209 && unity->module_bits == 0x101 &&
              unity->library_bits == 1 && unity->startup == NativeStartup::stateless &&
              unity->exports.size() == 2 && unity->exports.front().nid == "WkwEd3N7w0Y" &&
              unity->exports.front().address == scoped_services + 0x372 &&
              locations.insert(unity->exports.front().address).second, "missing qualified exception install");
        check(unity->exports.back().nid == "il03nluKfMk" &&
              unity->exports.back().address == scoped_services + 0x374 &&
              locations.insert(unity->exports.back().address).second, "missing qualified exception raise");
        for (const auto& d : actual.native_dependencies)
            if (&d != &*unity)
                for (auto nid : {"WkwEd3N7w0Y", "il03nluKfMk"})
                    check(!std::ranges::count(d.exports, nid, &NativeExport::nid), "leaked exception offer");
        services::ScopedExceptions handlers, restored;
        auto unexpected = [](auto) { throw std::runtime_error("unexpected delivery"); };
        check(handlers.raise(11, true, unexpected) == 0x80020016 &&
              handlers.raise(1, false, unexpected) == 0x80020016 &&
              handlers.raise(30, false, unexpected) == 0x80020003, "invalid signal or target");
        stops("missing_guest_signal_handler", [&] { handlers.raise(30, true, unexpected); });
        auto executable = [](uint64_t at) { return at == text || at == text + 4; };
        for (auto signal : {1u, 4u, 8u, 10u, 11u, 30u}) {
            check(handlers.install(signal, 0, executable) == 0x80020016 &&
                  handlers.install(signal, slots, executable) == 0x80020016 &&
                  !handlers.install(signal, text, executable) &&
                  handlers.install(signal, text + 4, executable) == 0x80020023, "guest exception handler");
        }
        for (auto signal : {0u, 2u, 9u, 31u, UINT32_MAX})
            check(handlers.install(signal, text, executable) == 0x80020016, "invalid guest signal");
        check(!restored.install(30, text + 4, executable), "leaked guest handler");
        auto save = [&](const auto& fields) {
            check(std::ranges::all_of(fields, [](auto at) { return at == text; }), "replaced guest handler");
            auto load = [&](auto& output) { output = fields; };
            stops("checkpoint_exception_handler", [&] {
                restored.checkpoint(load, [](auto) { return false; });
            });
            restored.checkpoint(load, executable);
        };
        handlers.checkpoint(save, executable);
        uint64_t raised{};
        check(!restored.raise(30, true, [&](uint64_t target) { raised = target; }) && raised == text,
              "restored exception handler target");
        check(restored.install(1, text, executable) == 0x80020023, "missing restored handler");
        auto binding = [&](bool kernel, std::string_view nid, uint64_t address) {
            const auto& entries = (kernel ? dep : posix)->exports;
            const auto& other = (kernel ? posix : dep)->exports;
            const auto it = std::ranges::find(entries, nid, &NativeExport::nid);
            check(it != entries.end() && it->address == address && std::ranges::count(entries, nid, &NativeExport::nid) == 1 &&
                  !std::ranges::count(other, nid, &NativeExport::nid) && locations.insert(address).second,
                  "worker trap identity");
        };
        for (size_t i = 0; i < services::scoped_event_flag_nids.size(); ++i)
            binding(true, services::scoped_event_flag_nids[i], scoped_services + 0x360 + 2 * i);
        binding(true, "6UgtwV+0zb4", user_trap + 36);
        binding(true, "vNe1w4diLCs", scoped_services + 0x342);
        binding(true, "onNY9Byn-W8", scoped_services + 0x350);
        binding(true, "3kg7rT0NQIs", scoped_services + 0x352);
        binding(false, "QcteRwbsnV0", scoped_services + 0x2d2);
        binding(false, posix_equal_nid, scoped_services + 0x2d4);
        binding(false, posix_detach_nid, scoped_services + 0x2d6);
        for (size_t i = 0; i < services::posix_io_nids.size(); ++i)
            binding(false, services::posix_io_nids[i], scoped_services + 0x2d8 + 2 * i);
        binding(true, services::kernel_fchmod_nid, scoped_services + 0x370);
        for (size_t i = 0; i < services::scoped_kernel_core_nids.size(); ++i)
            binding(true, services::scoped_kernel_core_nids[i], scoped_services + 0x380 + 2 * i);
        for (size_t i = 0; i < scoped_worker_nids.size(); ++i) {
            const auto nid = scoped_worker_nids[i];
            binding(false, nid, scoped_services + 0x2a0 + 2 * i);
            check(scoped_worker_operation(nid) == nid && scoped_worker_result(nid, 22) == 22,
                  "POSIX worker ABI changed");
        }
        check(scoped_worker_operation("6UgtwV+0zb4") == "Jmi+9w9u0E4" &&
              scoped_worker_operation("onNY9Byn-W8") == "h9CcP3J0oVM" &&
              scoped_worker_operation("3kg7rT0NQIs") == "FJrT5LuUBAU" &&
              scoped_worker_operation("YvmY5Jf0VYU") == "YvmY5Jf0VYU", "worker aliases");
    }
    // Verify added offers separately so the original module export counts
    // and address assertions still cover every pre-existing provider.
    auto batch_count = [](const NativeDependency& dep) {
        return size_t(std::ranges::count_if(dep.exports, [&](const auto& e) {
            if (e.address < batch_first || e.address >= batch_end) return false;
            auto& item = batch_imports[(e.address - batch_first)/2];
            check(!(e.address & 1) && item.module == dep.dependency && item.library == dep.library &&
                  item.module_version == dep.module_bits && item.nid == e.nid &&
                  e.kind == SymbolKind::function && dep.library_bits == 1 && dep.abi == 0x209,
                  "invalid batch export");
            return true;
        }));
    };
    for (auto& dep : actual.native_dependencies) batch_count(dep);
    check(std::ranges::any_of(actual.native_dependencies,[](const auto& dep) {
        return dep.dependency=="libSceAgc.prx" && dep.library=="libSceAgc" &&
               std::ranges::any_of(dep.exports,[](const auto& e) {
                   return e.nid==ps5::services::Batch4::fusion_postfix && e.address>=batch_first &&
                          e.address<batch_end && batch_imports[(e.address-batch_first)/2].group==4;
               });
    }),"missing shader fusion alias");
    size_t extended_stops = 0;
    for (size_t i=0; i<extended_imports.size(); ++i) {
        const auto& ext = extended_imports[i];
        const auto pc = extended_first + 2*i;
        if (ext.nid == "3cUUypQzMiI") {
            loader::Plan throws;
            auto& bound = throws.bindings.emplace_back();
            bound.symbol = "vkuuLfhnSZI#A#B";
            bound.required.module = "libc.prx";
            bound.required.kind = loader::SymbolKind::function;
            bound.value = bound.selected.emplace().address = scoped_services + 0x118;
            bound.decision = loader::BindingDecision::bound;
            check(extended_terminal(pc) && !extended_terminal(pc, &throws), "typed catch return qualification");
            bound.deferred = true;
            check(extended_terminal(pc, &throws), "deferred throw enabled catch");
            bound.deferred = false;
            bound.required.module = "other";
            check(extended_terminal(pc, &throws), "foreign throw enabled catch");
        }
        if (extended_terminal(pc)) {
            ++extended_stops;
            check(ext.service == ExtendedService::libc && !extended_terminal(pc+1), "terminal identity");
        }
        const auto dep = std::ranges::find_if(actual.native_dependencies, [&](const auto& d) {
            return d.dependency == ext.module && d.library == ext.library;
        });
        check(dep != actual.native_dependencies.end() && dep->startup != NativeStartup::offline_lazy,
              "missing extended dependency");
        const auto e = std::ranges::find(dep->exports, ext.nid, &NativeExport::nid);
        check(e != dep->exports.end() && e->address == pc && std::ranges::count(dep->exports, ext.nid, &NativeExport::nid) == 1 &&
              &extended_import(pc, ext.module, ext.nid) == &ext, "extended export identity");
        stops("invalid_extended_slot", [&] { extended_import(pc+1, ext.module, ext.nid); });
        stops("invalid_extended_binding", [&] { extended_import(pc, "other", ext.nid); });
        stops("invalid_extended_binding", [&] { extended_import(pc, ext.module, "other"); });
    }
    check(extended_stops == 5, "extended terminal count");
    auto check_optional_exports = [&](std::string_view module, const auto& ids, uint64_t offset) {
        const auto dep = std::ranges::find(actual.native_dependencies, module, &NativeDependency::dependency);
        check(dep != actual.native_dependencies.end() && dep->startup == NativeStartup::stateless,
              "missing offline dependency");
        for (auto nid : ids) {
            const auto e = std::ranges::find(dep->exports, nid, &NativeExport::nid);
            check(e != dep->exports.end() && e->address == scoped_services + offset, "offline slot identity");
            offset += 2;
        }
    };
    check_optional_exports("libSceVoiceQoS.prx", services::scoped_voice_extra_nids, 0x780);
    check_optional_exports("libSceNpSessionSignaling.prx", services::scoped_signaling_extra_nids, 0x798);
    check_optional_exports("libSceNpSessionSignaling.prx", services::scoped_signaling_plugin_nids, 0x5c4);
    check_optional_exports("libSceErrorDialog.prx", services::scoped_error_extra_nids, 0x7a8);
    check_optional_exports("libSceVrSetupDialog.prx", services::guest_vr_setup_nids, 0x7e4);
    check_optional_exports("libSceWebBrowserDialog.prx", services::browser_cookie_nids, 0x7f0);
    check_optional_exports("libSceAvPlayer.native.prx", services::scoped_av_nids, 0x7b0);
    check_optional_exports("libSceAudioIn.prx", services::audio_in_nids, 0x730);
    check_optional_exports("libSceSystemService.prx", services::scoped_platform_nids, 0x650);
    check_optional_exports("libScePad.prx", services::scoped_pad_extra_nids, 0x630);
    check_optional_exports("libSceVideoOut.prx", scoped_video_extra_nids, scoped_video_extra_offset);
    // Challenges, tournaments and controller settings have no verified
    // offline UI or unavailable result. Preserve their lazy failure.
    for (const auto& dep : actual.native_dependencies)
        if (dep.library == "libSceSystemService")
            for (auto nid : {"sPuK5ic3GD4", "gELp9ue2ccQ", "w9wlKcHrmm8"})
                check(!std::ranges::count(dep.exports, nid, &NativeExport::nid), "unmodeled system UI");
    {
        const auto ajm = std::ranges::find(actual.native_dependencies, "libSceAjm", &NativeDependency::library);
        check(ajm != actual.native_dependencies.end() && ajm->dependency == "libSceAjm.native.prx" &&
              ajm->module == "libSceAjm" && ajm->startup == NativeStartup::stateless &&
              ajm->exports.size() == services::scoped_ajm_nids.size() + services::media_ajm_nids.size(), "AJM identity");
        for (auto nid : services::scoped_ajm_nids) {
            const auto entry = std::ranges::find(ajm->exports, nid, &NativeExport::nid);
            check(entry != ajm->exports.end() && scoped_ajm_call(entry->address, ajm->dependency, nid) &&
                  !scoped_ajm_call(entry->address + 1, ajm->dependency, nid) &&
                  !scoped_ajm_call(entry->address + 2, ajm->dependency, nid) &&
                  !scoped_ajm_call(entry->address, "other.prx", nid), "AJM trap identity");
        }
    }
    {
        const auto api = std::ranges::find(actual.native_dependencies, web_model_module, &NativeDependency::dependency);
        check(api != actual.native_dependencies.end(), "missing web models");
        for (size_t i = 0; i < web_methods.size(); ++i) {
            const auto& method = web_methods[i];
            const auto pc = web_model_first + 2 * i;
            const auto e = std::ranges::find(api->exports, method.nid, &NativeExport::nid);
            check(e != api->exports.end() && e->address == pc && e->kind == SymbolKind::function &&
                  &web_method(pc, api->dependency, method.nid) == &method, "model identity");
            stops("invalid_web_model_binding", [&] { web_method(pc + 1, api->dependency, method.nid); });
            stops("invalid_web_model_binding", [&] { web_method(pc, "other.prx", method.nid); });
            stops("invalid_web_model_binding", [&] { web_method(pc, api->dependency, "unknown"); });
        }
    }
    auto check_audio = [&](std::string_view name, const auto& ids) {
        const auto dep = std::ranges::find(actual.native_dependencies, name, &NativeDependency::library);
        check(dep != actual.native_dependencies.end() && dep->dependency == "libSceAudioOut.prx" &&
              dep->module == "libSceAudioOut", "audio library identity");
        for (auto nid : ids) {
            const auto entry = std::ranges::find(dep->exports, nid, &NativeExport::nid);
            check(entry != dep->exports.end() && scoped_audio_call(entry->address, dep->dependency, nid) &&
                  !scoped_audio_call(entry->address + 1, dep->dependency, nid) &&
                  !scoped_audio_call(entry->address, "other.prx", nid), "audio trap identity");
        }
    };
    check_audio("libSceAudioOut", services::scoped_audio_nids);
    check_audio("libSceAudioOut2", services::scoped_audio2_nids);
    for (size_t i = 0; i < web_modules.size(); ++i) {
        const auto d = std::ranges::find(actual.native_dependencies, web_modules[i], &NativeDependency::dependency);
        check(d != actual.native_dependencies.end() && d->startup == NativeStartup::stateless &&
              d->exports.size() == batch_count(*d) + size_t(std::ranges::count(web_modules, web_modules[i])) +
                  std::ranges::count(extended_imports, web_modules[i], &ExtendedImport::module) +
                  (web_modules[i] == "libSceNet.prx" ? services::scoped_resolver_nids.size() :
                   web_modules[i] == "libSceHttp.prx" ? services::scoped_http_response_nids.size() : 0),
              "offline web dependency");
        const auto nid = services::scoped_web_nids[i];
        const auto it = std::ranges::find_if(d->exports, [&](const auto& e) { return e.nid == nid; });
        check(it != d->exports.end() && scoped_web_call(it->address, d->dependency, nid) &&
              !scoped_web_call(it->address, "other.prx", nid) &&
              !scoped_web_call(it->address + 1, d->dependency, nid), "web export mismatch");
    }
    auto check_network = [&](std::string_view module, const auto& ids) {
        const auto dep = std::ranges::find(actual.native_dependencies, module, &NativeDependency::dependency);
        for (auto nid : ids) {
            const auto it = std::ranges::find(dep->exports, nid, &NativeExport::nid);
            check(it != dep->exports.end() && it->kind == SymbolKind::function &&
                  it->address >= fallback_base && it->address < fallback_end &&
                  !scoped_web_call(it->address, module, nid), "missing network fallback");
            const auto& slot = fallback_offers[(it->address - fallback_base) / 2];
            check(slot.dependency == module && slot.library == dep->library && slot.nid == nid, "wrong network slot");
            for (auto& other : actual.native_dependencies)
                if (&other != &*dep) check(!std::ranges::count(other.exports, nid, &NativeExport::nid),
                                          "network export leaked across libraries");
        }
    };
    check_network("libSceNet.prx", services::scoped_resolver_nids);
    check_network("libSceHttp.prx", services::scoped_http_response_nids);
    services::ScopedOffline offline, other_offline;
    stops("share_not_loaded", [&] { offline.share("nBDD66kiFW8"); });
    check(!offline.load_share(), "load share");
    for (auto nid : services::scoped_share_nids) check(!offline.share(nid), "share");
    stops("unsupported_share_call", [&] { offline.share("unknown"); });
    const auto& [save_init, transaction, save_term] = services::scoped_save_nids;
    check(offline.save(transaction) == uint32_t(-2137063423) && !offline.save(save_init) &&
          !offline.save(save_init) && offline.save(transaction) == 1 && !offline.save(save_term) &&
          offline.save(transaction) == 2 && !offline.save(save_term) &&
          offline.save(transaction) == uint32_t(-2137063423) && !other_offline.save(save_init) &&
          other_offline.save(transaction) == 1, "session transaction IDs");
    const auto user_dep = std::ranges::find(actual.native_dependencies,
        "libSceUserService.prx", &NativeDependency::dependency);
    check(user_dep != actual.native_dependencies.end(), "missing UserService");
    for (auto nid : services::scoped_user_nids) {
        auto matches = [&](const auto& e) { return e.nid == nid; };
        check(std::ranges::count_if(user_dep->exports, matches) == 1, "UserService binding");
        const auto pc = std::ranges::find_if(user_dep->exports, matches)->address;
        if (nid == services::user_service_initialize_nid) check(pc == user_trap, "user init displaced");
        if (nid == services::initial_user_nid) check(pc == user_trap + 4, "initial user displaced");
    }
    const auto content_dep = std::ranges::find(actual.native_dependencies,
        "libSceAppContent.prx", &NativeDependency::dependency);
    check(content_dep != actual.native_dependencies.end() &&
          content_dep->module == "libSceAppContentUtil" && content_dep->library == "libSceAppContent" &&
          content_dep->startup == NativeStartup::stateless && content_dep->exports.size() == 2 + batch_count(*content_dep),
          "AppContent identity");
    for (const auto& d : actual.native_dependencies)
        for (const auto& e : d.exports)
            if (e.nid == services::strcmp_nid || e.nid == services::memcmp_nid ||
                e.nid == services::counter_nid || e.nid == services::counter_frequency_nid)
                check(e.address < fallback_base || e.address >= fallback_end, "fallback shadowed primary");
    auto engine = cpu::unicorn();
    engine->map(text, 4096, 5);
    engine->map(slots, 4096, 6);
    json_lifecycle(*engine);
    np_manager_lifecycle(*engine);
    {
        ScopedUpdateModule update;
        stops("game_update_not_loaded", [&] { update.dispatch("YJtKLttI9fM", engine->memory(), {}); });
        stops("unsupported_sysmodule_id", [&] { update.unload(0x100cc); });
        check(update.unload(0xcc) == 0x805a1001 && !update.load() && !update.load() &&
              !update.unload(0xcc) && !update.dispatch("YJtKLttI9fM", engine->memory(), {}) &&
              !update.unload(0xcc) && !update.load() &&
              !update.dispatch("YJtKLttI9fM", engine->memory(), {}), "GameUpdate module reload");
    }
    game_update_lifecycle(*engine);
    trophy_lifecycle(*engine);
    pad_lifecycle(*engine);
    diagnostic_format(*engine);
    {
        ScopedUds uds;
        auto call = [&](auto nid, uint64_t a, uint64_t b = 0) {
            return uds.dispatch(nid, engine->memory(), {.rdi = a, .rsi = b});
        };
        constexpr auto params = output + 128;
        engine->write(params, std::bit_cast<std::array<uint8_t, 16>>(
            std::array<uint64_t, 2>{16, services::Uds::pool_size}));
        stops("uds_not_loaded", [&] { call(services::uds_initialize_nid, params); });
        stops("unsupported_sysmodule_id", [&] { uds.load(0x10105); });
        check(!uds.load(0x105), "UDS module");
        for (auto pair : {std::array<uint64_t, 2>{16, 0}, std::array<uint64_t, 2>{8, 1}}) {
            engine->write(params, std::bit_cast<std::array<uint8_t, 16>>(pair));
            stops("unsupported_uds_parameters", [&] { call(services::uds_initialize_nid, params); });
        }
        engine->write(params, std::bit_cast<std::array<uint8_t, 16>>(
            std::array<uint64_t, 2>{16, UINT64_MAX}));
        services::Uds profiled;
        stops("unsupported_uds_parameters", [&] { profiled.initialize(engine->memory(), params); });
        check(!call(services::uds_initialize_nid, params) &&
              !call(services::uds_create_context_nid, params + 16, 1) &&
              !call(services::uds_create_handle_nid, params + 20) &&
              !call(services::uds_register_context_nid, load<uint32_t>(*engine, params + 16),
                    load<uint32_t>(*engine, params + 20)), "scoped UDS lifecycle");
        constexpr auto stats = params + 32;
        engine->write(stats, std::bit_cast<std::array<uint8_t, 24>>(
            std::array<uint64_t, 3>{1, 2, 3}));
        check(!call("su7jW3VDDb4", stats) && !load<uint64_t>(*engine, stats) &&
              !load<uint64_t>(*engine, stats + 8) && !load<uint64_t>(*engine, stats + 16),
              "scoped UDS memory stat");
        stops("unsupported_scoped_service", [&] { call("unknown", 0); });
        check(!uds.load(0x105) && !uds.unload() && uds.loaded() &&
              !call("su7jW3VDDb4", stats), "UDS nested load");
        check(!uds.unload() && !uds.loaded() && uds.unload() == 0x805a1001u, "UDS final unload");
        stops("uds_not_loaded", [&] { call(services::uds_initialize_nid, params); });
        check(!uds.load(0x105) && !call(services::uds_initialize_nid, params) &&
              !call(services::uds_create_context_nid, params + 16, 1), "UDS fresh context after reload");
        ScopedUds initial;
        constexpr uint64_t high = 0xdeadbeef00000000ULL;
        constexpr auto context_out = params + 24, handle_out = params + 28;
        engine->write(context_out, std::array<uint8_t, 8>{});
        auto invoke = [&](auto nid, cpu::Registers regs) {
            return initial.dispatch(nid, engine->memory(), regs);
        };
        check(!initial.load(0x105) && !invoke(services::uds_initialize_nid, {.rdi = params}) &&
              !invoke(services::uds_create_context_nid, {.rdi = context_out, .rsi = high | 0x10000000,
                                                        .rdx = high | 7, .rcx = params}) &&
              !invoke(services::uds_create_handle_nid, {.rdi = handle_out}), "initial user UDS context");
        const auto context = load<uint32_t>(*engine, context_out);
        const auto handle = load<uint32_t>(*engine, handle_out);
        check(context == services::Uds::context_id && handle == services::Uds::handle_id, "UDS issued IDs");
        auto associate = [&](uint32_t ctx, uint32_t request) {
            return invoke(services::uds_register_context_nid,
                          {.rdi = high | ctx, .rsi = high | request, .rdx = params});
        };
        stops("invalid_uds_registration", [&] { associate(context + 1, handle); });
        stops("invalid_uds_registration", [&] { associate(context, handle + 1); });
        check(!associate(context, handle), "UDS low 32-bit registration");
        stops("uds_already_registered", [&] { associate(context, handle); });
    }
    {
        services::ScopedNp np;
        constexpr auto web = 0x115, json_id = 0xe7;
        check(!np.json_loaded() && !np.load(web) && np.loaded(json_id) && np.json_loaded(), "web owns Json2");
        check(!np.count(json_id) && np.unload(json_id) == 0x805a1001 && np.json_loaded(),
              "direct unload cannot consume a dependency");
        check(!np.load(web) && !np.unload(web, true) && np.json_loaded(), "nested web ownership");
        stops("scoped_np_module_in_use", [&] { np.unload(web, true); });
        check(np.count(web) == 1 && np.json_loaded(), "busy web release is atomic");
        check(!np.load(json_id) && !np.unload(json_id, true) && np.json_loaded() &&
              !np.unload(web) && !np.json_loaded(), "web outlives direct Json2 load");
        check(!np.load(json_id) && !np.load(web) && !np.unload(web, true) && np.json_loaded() &&
              !np.unload(json_id) && !np.json_loaded(), "direct Json2 load outlives web");
        const auto& [params, destroy, context, init, term] = services::scoped_np_nids;
        auto call = [&](auto id, uint64_t a, uint64_t b = 0) {
            return np.dispatch(id, engine->memory(), {.rdi = a, .rsi = b});
        };
        stops("np_web_not_loaded", [&] { call(params, output); });
        stops("unsupported_sysmodule_id", [&] { np.load(0x10115); });
        for (auto module : services::scoped_np_modules) {
            check(!np.load(module) && !np.load(module) && np.count(module)==2, "nested offline module");
            check(!np.unload(module,true) && np.count(module)==1, "partial module unload");
            if (module == 0xe7) stops("scoped_np_module_in_use", [&] { np.unload(module,true); });
            check(!np.unload(module) && !np.count(module) && np.unload(module)==0x805a1001 &&
                  !np.load(module) && !np.unload(module), "offline module reload");
        }
        check(!np.load(web), "load web for context");
        constexpr auto ctx = output + 48;
        engine->write(output + 20, std::array<uint8_t,4>{7});
        check(!call(params, output) && load<uint32_t>(*engine, output+16) == 700 &&
              load<uint32_t>(*engine, output+20) == 7 && load<uint64_t>(*engine, output+24) == 32768 &&
              load<uint32_t>(*engine, output+32) == 524288, "NP params layout");
        check(!call(context, ctx) && !load<uint64_t>(*engine, ctx) &&
              call(init, output, text) == 0x80553503 && !call(init, output, ctx) &&
              load<uint64_t>(*engine, ctx) && call(init, output, ctx) == 0x80553511, "offline NP context");
        stops("scoped_np_module_in_use", [&] { np.unload(web); });
        check(np.json_loaded() && !call(destroy, output) && !call(term, ctx) && !load<uint64_t>(*engine, ctx) &&
              call(term, ctx) == 0x80553502 && !np.unload(web) && !np.json_loaded(), "offline NP release");
    }
    const auto math_thread = engine->create({.rip = text});
    unsigned primary_count = 0;
    for (const auto& d : actual.native_dependencies) {
        if (d.dependency != "libc.prx") continue;
        for (const auto& e : d.exports) {
            using namespace services;
            constexpr std::array<std::string_view, 9> ids{
                sinf_nid, cosf_nid, fmodf_nid, log2f_nid, exp2f_nid, atan2f_nid, asinf_nid, atanf_nid, sincosf_nid};
            if (!std::ranges::count(ids, e.nid)) continue;
            check(e.address < fallback_base || e.address >= fallback_end, "primary math shadowed");
            engine->set_scalar_result(math_thread, 1.f);
            check(!primary_scalar(*engine, math_thread, e.address + 1, e.nid, {}), "wrong primary trap");
            if (e.nid == sincosf_nid) {
                sincos_outputs(*engine, math_thread, e.address);
            } else if (e.nid == fmodf_nid) {
                stops("unsupported_fmodf_arguments", [&] { primary_scalar(*engine, math_thread, e.address, e.nid, {}); });
            } else {
                check(primary_scalar(*engine, math_thread, e.address, e.nid, {}), "primary math missing");
                if (e.nid == log2f_nid) check(engine->scalar_args(math_thread)[0] == 0.f, "primary log2");
            }
            ++primary_count;
        }
    }
    check(primary_count == 9, "primary math coverage");
    // Only this isolated engine runs instructions to seed XMM1.
    auto math_cpu = cpu::unicorn();
    math_cpu->map(text, 4096, 5);
    math_cpu->map(slots, 4096, 6);
    {
        using namespace services;
        // Seed a nonzero exponent in XMM1 independently of XMM0 and EDI.
        math_cpu->write(text, std::array<uint8_t, 5>{0xf2, 0x0f, 0x10, 0x0f, 0xcc}); // movsd xmm1,[rdi]
        math_cpu->write(slots + 3968, std::bit_cast<std::array<uint8_t, 8>>(3.0));
        const auto thread = math_cpu->create({.rip = text, .rdi = slots + 3968});
        check(math_cpu->run(thread, 4, std::chrono::steady_clock::now() + std::chrono::seconds(1), 0).reason ==
              cpu::Reason::service && math_cpu->double_arg(thread, 1) == 3., "primary exponent seed");
        struct Case { std::string_view nid; double input, expected; };
        constexpr std::array cases{
            Case{ldexp_nid, 0x1.0000000000001p0, 0x1.0000000000001p-2},
            Case{log_nid, 1., 0.}, Case{exp_nid, 0., 1.}, Case{pow_nid, 2., 8.},
            Case{pow_nid, -2., -8.}, Case{pow_nid, -0., -0.}, Case{pow_nid, 0., 0.},
            Case{cos_nid, 0., 1.}, Case{sin_nid, -0., -0.}
        };
        const auto libc_dep = std::ranges::find(actual.native_dependencies, "libc.prx", &NativeDependency::dependency);
        check(libc_dep != actual.native_dependencies.end(), "missing primary libc");
        for (auto [nid, input, expected] : cases) {
            const auto e = std::ranges::find_if(libc_dep->exports, [&](const auto& entry) { return entry.nid == nid; });
            check(e != libc_dep->exports.end() && (e->address < fallback_base || e->address >= fallback_end),
                  "primary double shadowed");
            math_cpu->set_double_result(thread, input);
            check(!primary_scalar(*math_cpu, thread, e->address + 1, nid, {}) &&
                  !primary_scalar(*math_cpu, thread, e->address, sinf_nid, {}) &&
                  math_cpu->double_arg(thread) == input, "wrong primary double identity");
            check(primary_scalar(*math_cpu, thread, e->address, nid, {.rdi = 0x12345678fffffffeull}) &&
                  std::bit_cast<uint64_t>(math_cpu->double_arg(thread)) == std::bit_cast<uint64_t>(expected) &&
                  math_cpu->double_arg(thread, 1) == 3., "primary double ABI");
            if (nid == log_nid) {
                math_cpu->set_double_result(thread, -1.);
                stops("unsupported_math_argument", [&] { primary_scalar(*math_cpu, thread, e->address, nid, {}); });
                check(math_cpu->double_arg(thread) == -1., "primary double error clobber");
            }
        }
    }
    check(scoped_pow(0., 0.) == 1. && scoped_pow(0., .5) == 0. &&
          scoped_pow(-2., -2.) == .25, "finite scoped pow");
    stops("unsupported_math_argument", [] { scoped_pow(-2., .5); });
    stops("unsupported_math_argument", [] { scoped_pow(-0., -1.); });
    stops("unsupported_math_result", [] { scoped_pow(2., 1024.); });
    check(!scoped_system_param(engine->memory(), 400, output) && load<uint32_t>(*engine, output) == 1, "locale");
    check(scoped_system_param(engine->memory(), 1000, output) == 0x80a10003 &&
          load<uint32_t>(*engine, output) == 1, "PS4 setting mutated output");
    check(!scoped_system_param(engine->memory(), 4, output) && !load<uint32_t>(*engine, output), "UTC");
    check(scoped_system_param(engine->memory(), 5, text) == 0x80a10003, "readonly parameter");
    const auto& [area, receive, init_dialog, launch] = scoped_system_nids;
    check(scoped_system(area, engine->memory(), {.rdi = slots+4096-132}) == 0 &&
          load<float>(*engine, slots+4096-132) == 1.f && !load<uint32_t>(*engine, slots+4092), "safe area");
    check(scoped_system(area, engine->memory(), {.rdi = slots+4096-131}) == 0x80a10003 &&
          scoped_system(receive, engine->memory(), {}) == 0x80a10004, "offline event status");
    check(scoped_system(init_dialog, engine->memory(), {.rax = 7, .rdi = slots+4032}) == 7 &&
          load<uint64_t>(*engine, slots+4032) == 64 && load<int32_t>(*engine, slots+4044) == -1,
          "dialog ABI");
    stops("invalid_player_dialog_param", [&] { scoped_system(init_dialog, engine->memory(), {}); });
    check(scoped_system(launch, engine->memory(), {}) == 0x80a10003 &&
          scoped_system(launch, engine->memory(), {.rdi = slots+4032}) == 0, "offline dialog");
    services::Random random, independent;
    services::FallbackKernel kernel;
    const auto libc_dep = std::ranges::find(actual.native_dependencies, "libc.prx", &NativeDependency::dependency);
    check(libc_dep != actual.native_dependencies.end(), "missing libc dependency");
    const auto formatter = std::ranges::find(libc_dep->exports, services::scoped_vsnprintf_nid,
                                              &NativeExport::nid);
    check(formatter != libc_dep->exports.end() && formatter->kind == SymbolKind::function &&
          std::ranges::count(libc_dep->exports, services::scoped_vsnprintf_nid, &NativeExport::nid) == 1 &&
          formatter->address >= traps + 3 * page && formatter->address < traps + 4 * page &&
          formatter->address % 16 == 0 &&
          std::ranges::count(libc_dep->exports, formatter->address, &NativeExport::address) == 1,
          "vsnprintf needs a unique primary libc slot");
    for (const auto& [nid, trap] : std::array{std::pair{services::wcscpy_nid, wcscpy_trap},
                                              std::pair{services::swprintf_nid, swprintf_trap}}) {
        const auto wide = std::ranges::find(libc_dep->exports, nid, &NativeExport::nid);
        check(wide != libc_dep->exports.end() && wide->address == trap &&
              std::ranges::count(libc_dep->exports, nid, &NativeExport::nid) == 1, "wide libc primary trap");
    }
    const auto primary_seed = std::ranges::find(libc_dep->exports, services::srand_nid, &NativeExport::nid);
    check(primary_seed != libc_dep->exports.end() && primary_seed->address == srand_trap,
          "primary srand binding");
    // Only the synthetic catalog omits the primary provider.
    const auto seed_export = std::ranges::find(dep.exports, services::srand_nid, &NativeExport::nid);
    check(seed_export != dep.exports.end() && seed_export->address >= fallback_base &&
          seed_export->address < fallback_end, "missing fallback srand offer");
    Binding seed;
    seed.symbol = "VPbJwTCgME0#A#B";
    seed.type = 7;
    seed.required = {"libc.prx", 0x209, "257/1", SymbolKind::function, seed.symbol};
    seed.selected = Provider{seed.required, ProviderSource::runtime, seed_export->address};
    seed.decision = BindingDecision::bound;
    seed.value = seed_export->address;
    check(fallback_dispatch(kernel, engine->memory(), seed.value, seed,
                            {.rax = 42, .rdi = 0x100000000ull}, nullptr, nullptr, 0, &random) == 42 &&
          random.next() == 0 && independent.next() == 0x1851f42d, "srand width and session isolation");
    stops("unsupported_float_math_arguments", [] { services::fallback_math("QI-x0SL8jhw", 2.f); });
    stops("unsupported_float_math_arguments", [] {
        services::guest_float_math(services::FloatMathOp::asin, 2.f, 0, 0);
    });
    stops("unsupported_sinf_argument", [] { services::guest_sinf(INFINITY); });
    stops("unsupported_cosf_argument", [] { services::guest_cosf(INFINITY); });
    stops("unsupported_float_math_arguments", [] {
        services::guest_float_math(services::FloatMathOp::atan, INFINITY, 0, 0);
    });
    stops("unsupported_float_math_arguments", [] {
        services::guest_float_math(services::FloatMathOp::atan2, 0, INFINITY, 0);
    });
    constexpr std::array nan_bits{0x7fc12345u, 0xffc12345u, 0x7f812345u, 0xff812345u};
    constexpr std::array<std::string_view,6> trig{
        services::asinf_nid, services::fallback_math_nids[4], services::sinf_nid,
        services::cosf_nid, services::fallback_math_nids[5], services::atanf_nid};
    for (auto nid : trig) {
        const auto offered = std::ranges::find(libc_dep->exports, nid, &NativeExport::nid);
        check(offered != libc_dep->exports.end(), "missing scalar trig");
        auto b = seed;
        b.symbol = std::string(nid) + "#A#B";
        b.required.identifier = b.selected->identity.identifier = b.symbol;
        b.value = b.selected->address = offered->address;
        const bool sine = nid == services::asinf_nid;
        constexpr uint64_t slot = slots + 3024;
        auto invoke = [&](uint64_t address) {
            if (nid != services::fallback_math_nids[4] && nid != services::fallback_math_nids[5])
                check(primary_scalar(*engine, math_thread, b.value, nid, {}, address), "missing trig adapter");
            else
                check(fallback_dispatch(kernel, engine->memory(), b.value, b, {.rax=19}, nullptr,
                      engine.get(), math_thread, nullptr, 0, nullptr, nullptr, nullptr, address) == 19,
                      "fallback trig changed RAX");
        };
        auto check_bits = [&](uint32_t input, uint32_t expected, uint32_t error) {
            engine->write(slot, std::bit_cast<std::array<uint8_t,8>>(0x1234567800000011ull));
            engine->set_scalar_result(math_thread, std::bit_cast<float>(input));
            invoke(slot);
            check(std::bit_cast<uint32_t>(engine->scalar_args(math_thread)[0]) == expected &&
                  load<uint64_t>(*engine, slot) == (0x1234567800000000ull | error),
                  "trig bits or thread errno");
        };
        if (!sine && nid != services::fallback_math_nids[4]) {
            for (auto bits : nan_bits) check_bits(bits, bits | 0x00400000u, 17);
            for (auto sign : {0u, 0x80000000u}) {
                check_bits(sign, nid == services::cosf_nid ? 0x3f800000u : sign, 17);
                if (nid == services::atanf_nid)
                    check_bits(sign | 0x7f800000u, sign | 0x3fc90fdbu, 17);
                else
                    check_bits(sign | 0x7f800000u, 0xffc00000u, 33);
            }
            if (nid != services::atanf_nid) {
                engine->set_scalar_result(math_thread, INFINITY);
                stops("scoped_errno_write_denied", [&] { invoke(text); });
                check(engine->scalar_args(math_thread)[0] == INFINITY, "trig published before errno write");
            }
            continue;
        }
        for (float x : {-1.f, -.5f, -0.f, 0.f, .5f, 1.f})
            check_bits(std::bit_cast<uint32_t>(x), std::bit_cast<uint32_t>(sine ? std::asin(x) : std::acos(x)), 17);
        for (uint32_t bits : {0x3f800001u, 0xbf800001u, 0x7f7fffffu, 0x7f800000u, 0xff800000u})
            check_bits(bits, 0xffc00000u, 33);
        for (uint32_t bits : {0x7fc12345u, 0xffc12345u, 0x7f812345u, 0xff812345u})
            check_bits(bits, bits | 0x00400000u, 33);
        if (!sine) {
            // Feed acosf's out-of-domain result straight into cosf through
            // the guest register bank, retaining the original thread errno.
            check_bits(0x3f800001u, 0xffc00000u, 33);
            const auto cosine = std::ranges::find(libc_dep->exports, services::cosf_nid, &NativeExport::nid);
            check(cosine != libc_dep->exports.end() &&
                  primary_scalar(*engine, math_thread, cosine->address, cosine->nid, {}, slot) &&
                  std::bit_cast<uint32_t>(engine->scalar_args(math_thread)[0]) == 0xffc00000u &&
                  load<uint64_t>(*engine, slot) == 0x1234567800000021ull, "acosf to cosf domain propagation");
        }
        engine->set_scalar_result(math_thread, 2.f);
        stops("scoped_errno_write_denied", [&] { invoke(text); });
        check(engine->scalar_args(math_thread)[0] == 2.f, "inverse trig published after errno fault");
    }
    {
        const auto offer = std::ranges::find(libc_dep->exports, services::atan2f_nid, &NativeExport::nid);
        check(offer != libc_dep->exports.end(), "missing atan2f provider");
        auto angle = [&](uint32_t y, uint32_t x, uint32_t expected) {
            // The isolated MOVSD fixture above seeds XMM1 from a 64-bit slot.
            math_cpu->write(slots + 3968, std::bit_cast<std::array<uint8_t,8>>(uint64_t(x)));
            const auto id = math_cpu->create({.rip=text, .rdi=slots+3968});
            check(math_cpu->run(id,4,std::chrono::steady_clock::now()+std::chrono::seconds(1)).reason ==
                  cpu::Reason::service, "atan2f argument setup");
            math_cpu->set_scalar_result(id, std::bit_cast<float>(y));
            check(primary_scalar(*math_cpu,id,offer->address,services::atan2f_nid,{},text), "atan2f dispatch");
            const auto args = math_cpu->scalar_args(id);
            check(std::bit_cast<uint32_t>(args[0]) == expected && std::bit_cast<uint32_t>(args[1]) == x,
                  "atan2f result or XMM1 clobber");
        };
        for (auto bits : nan_bits) {
            angle(bits,0x7fc77777,bits | 0x00400000u);
            angle(0x3f800000,bits,bits | 0x00400000u);
        }
        for (auto sign : {0u, 0x80000000u}) {
            angle(sign | 0x7f800000,0xff800000,sign | 0x4016cbe4); // 3*pi/4
            angle(sign | 0x7f800000,0x7f800000,sign | 0x3f490fdb); // pi/4
            angle(sign | 0x7f800000,0x3f800000,sign | 0x3fc90fdb); // pi/2
            angle(sign | 0x3f800000,0x7f800000,sign);
            angle(sign | 0x3f800000,0xff800000,sign | 0x40490fdb);
            angle(sign,0x80000000,sign | 0x40490fdb); // signed pi
        }
    }
    for (std::string_view nid : {"RQXLbdT2lc4", "lhpd6Wk6ccs"}) {
        auto b = seed;
        const auto offered = std::ranges::find(libc_dep->exports, nid, &NativeExport::nid);
        check(offered != libc_dep->exports.end(), "missing scalar logarithm");
        b.symbol = std::string(nid) + "#A#B";
        b.required.identifier = b.selected->identity.identifier = b.symbol;
        b.value = b.selected->address = offered->address;
        constexpr uint64_t slot = slots + 3024;
        constexpr uint32_t old_error = 17;
        auto invoke = [&](uint64_t address) {
            return fallback_dispatch(kernel, engine->memory(), b.value, b, {.rax=19}, nullptr,
                                     engine.get(), math_thread, nullptr, 0, nullptr, nullptr, nullptr, address);
        };
        auto logarithm = [&](uint32_t input, uint32_t expected, uint32_t error = 17) {
            engine->write(slot, std::bit_cast<std::array<uint8_t,8>>(0x1234567800000000ull | old_error));
            engine->set_scalar_result(math_thread, std::bit_cast<float>(input));
            check(invoke(slot) == 19 &&
                  std::bit_cast<uint32_t>(engine->scalar_args(math_thread)[0]) == expected &&
                  load<uint64_t>(*engine, slot) == (0x1234567800000000ull | error),
                  "scalar logarithm ABI, result bits or guest errno");
        };
        const auto zero_error = nid == "RQXLbdT2lc4" ? 34u : old_error;
        logarithm(0, 0xff800000, zero_error);
        logarithm(0x80000000, 0xff800000, zero_error);
        logarithm(0xbf800000, 0xffc00000, 33);
        logarithm(0x80000001, 0xffc00000, 33);
        logarithm(0xff800000, 0xffc00000, 33);
        logarithm(0x7f800000, 0x7f800000);
        logarithm(0x7fc12345, 0x7fc12345);
        logarithm(0x7f812345, 0x7fc12345);
        logarithm(0xffc12345, 0xffc12345, 33);
        logarithm(0xff812345, 0xffc12345, 33);
        logarithm(0x3f800000, 0);
        engine->set_scalar_result(math_thread, -1.f);
        stops("scoped_errno_write_denied", [&] { invoke(text); });
        check(engine->scalar_args(math_thread)[0] == -1.f, "logarithm published after errno fault");
        for (uint32_t bits : {1u, 0x3f000000u, 0x42c80000u, 0x7f7fffffu}) {
            const auto x = std::bit_cast<float>(bits);
            logarithm(bits, std::bit_cast<uint32_t>(nid == "RQXLbdT2lc4" ? std::log(x) : std::log10(x)));
        }
    }
    for (auto nid : {services::wcstod_nid, services::wcstof_nid}) {
        auto b = seed;
        const auto offered = std::ranges::find(libc_dep->exports, nid, &NativeExport::nid);
        check(offered != libc_dep->exports.end(), "wide float missing");
        b.symbol = std::string(nid) + "#A#B";
        b.required.identifier = b.selected->identity.identifier = b.symbol;
        b.value = b.selected->address = offered->address;
        constexpr auto input = slots + 3000;
        engine->write(input, std::array<uint8_t, 10>{'2',0,'.',0,'5',0,'x',0,0,0});
        engine->set_double_result(math_thread, 0);
        check(fallback_dispatch(kernel, engine->memory(), b.value, b,
              {.rax = 19, .rdi = input, .rsi = input + 16}, nullptr, engine.get(), math_thread) == 19 &&
              load<uint64_t>(*engine, input + 16) == input + 6, "wide float ABI");
        check(nid == services::wcstod_nid ? engine->double_arg(math_thread) == 2.5 :
              engine->scalar_args(math_thread)[0] == 2.5f, "wide float XMM0");
    }
    for (size_t i = 0; i < 2; ++i) {
        const auto nid = services::scoped_split_nids[i];
        auto b = seed;
        const auto offered = std::ranges::find(libc_dep->exports, nid, &NativeExport::nid);
        check(offered != libc_dep->exports.end(), "modf missing");
        b.symbol = std::string(nid) + "#A#B";
        b.required.identifier = b.selected->identity.identifier = b.symbol;
        b.value = b.selected->address = offered->address;
        constexpr auto integral = slots + 3040;
        if (i) engine->set_scalar_result(math_thread, -5.25f);
        else engine->set_double_result(math_thread, -5.25);
        check(fallback_dispatch(kernel, engine->memory(), b.value, b,
              {.rax = 19, .rdi = integral}, nullptr, engine.get(), math_thread) == 19, "modf ABI");
        check(i ? engine->scalar_args(math_thread)[0] == -0.25f && load<float>(*engine, integral) == -5.f :
                  engine->double_arg(math_thread) == -0.25 && load<double>(*engine, integral) == -5., "modf XMM0");
    }
    for (auto nid : scoped_double_nids) {
        auto b = seed;
        const auto offer = std::ranges::find(libc_dep->exports, nid, &NativeExport::nid);
        check(offer != libc_dep->exports.end(), "double export");
        b.symbol = std::string(nid) + "#A#B";
        b.required.identifier = b.selected->identity.identifier = b.symbol;
        b.value = b.selected->address = offer->address;
        const auto thread = math_cpu->create({.rip = text});
        math_cpu->set_double_result(thread, -2.5);
        auto invoke = [&] { return fallback_dispatch(kernel, math_cpu->memory(), b.value, b,
                                    {.rax = 7}, nullptr, math_cpu.get(), thread); };
        if (nid == scoped_double_nids[0]) {
            stops("unsupported_double_arguments", invoke);
            math_cpu->write(slots + 3968, std::bit_cast<std::array<uint8_t, 8>>(2.0));
            const auto seeded = math_cpu->create({.rip = text, .rdi = slots + 3968});
            check(math_cpu->run(seeded, 4, std::chrono::steady_clock::now() + std::chrono::seconds(1), 0).reason ==
                  cpu::Reason::service, "fmod denominator");
            math_cpu->set_double_result(seeded, -2.5);
            check(fallback_dispatch(kernel, math_cpu->memory(), b.value, b, {}, nullptr,
                                    math_cpu.get(), seeded) == 0 && math_cpu->double_arg(seeded) == -0.5,
                  "fmod ABI");
        }
        else check(invoke() == 7 && math_cpu->double_arg(thread) ==
                   (nid == scoped_double_nids[1] ? std::atan2(-2.5, 0.) : -3.), "double ABI");
    }
    map_locale_tables(*engine);
    {
        auto b = seed;
        const auto offer = std::ranges::find(libc_dep->exports, scoped_setlocale_nid, &NativeExport::nid);
        check(offer != libc_dep->exports.end(), "setlocale export");
        b.symbol = "PtsB1Q9wsFA#A#B";
        b.required.identifier = b.selected->identity.identifier = b.symbol;
        b.value = b.selected->address = offer->address;
        auto select = [&](uint64_t name) {
            return fallback_dispatch(kernel, engine->memory(), b.value, b, {.rdi = 6, .rsi = name});
        };
        constexpr auto last = slots + page - 1;
        engine->write(last - 2, std::array<uint8_t, 3>{'C', 'x', 0});
        check(select(0) == c_locale && select(c_locale) == c_locale && select(last) == c_locale &&
              !select(last - 2) && !select(UINT64_MAX) && load<uint16_t>(*engine, c_locale) == 'C',
              "bounded C locale");
        engine->write(last, std::array<uint8_t, 1>{'C'});
        check(!select(last) && engine->memory().write(c_locale, std::array<uint8_t, 1>{0}) !=
              cpu::CopyResult::ok, "locale read boundary and immutable result");
    }
    for (size_t i = 0; i < locale_nids.size(); ++i) {
        auto b = seed;
        b.symbol = std::string(locale_nids[i]) + "#A#B";
        b.required.identifier = b.selected->identity.identifier = b.symbol;
        b.value = b.selected->address = locale_first_trap + 2 * i;
        const auto addr = fallback_dispatch(kernel, engine->memory(), b.value, b, {});
        auto entry = [&](int c) { return load<uint16_t>(*engine, addr + 2 * c); };
        check(entry(-1) == (i ? 65535 : 0) && entry(255) == (i ? 255 : 0), "locale limits");
        check(i == 0 ? entry(9) == 0x4c0 && entry('A') == 3 && entry('0') == 33 && entry('!') == 8
                     : entry('A') == (i == 1 ? 'a' : 'A') && entry('z') == (i == 2 ? 'Z' : 'z'),
              "locale data");
        check(engine->memory().write(addr, std::array<uint8_t, 1>{0}) != cpu::CopyResult::ok, "locale mutable");
    }
    const auto rtc = [&](int i, uint64_t out, uint64_t in = 0) {
        return services::fallback_rtc(services::fallback_rtc_nids[i], engine->memory(),
                                      {.rdi = out, .rsi = in}, std::chrono::system_clock::time_point{});
    };
    check(!rtc(1, output) && load<uint64_t>(*engine, output) == 62135596800000000ull, "RTC epoch");
    check(!rtc(2, output, output) &&
          load<std::array<uint16_t, 8>>(*engine, output) == std::array<uint16_t, 8>{1970,1,1},
          "RTC tick conversion");
    check(!rtc(0, output) && rtc(0, 0) == 0x80b50002 && rtc(2, output, 0) == 0x80b50002 &&
          rtc(1, slots + 4090) == 0x80b50002, "RTC local time and range checks");
    engine->write(output, std::array<uint8_t, 16>{});
    const auto plan = make_plan();
    runtime::PreparedStartup startup;
    runtime::relocate(*engine, plan, startup);
    for (const auto& b : plan.bindings) {
        const auto pc = load<uint64_t>(*engine, b.target);
        check(pc == b.value && startup.targets.at(pc) == &b, "wrong scoped trap identity");
        check(load<uint8_t>(*engine, pc) == 0xcc, "missing scoped trap");
        if (b.type == 6) check(startup.function_slots.at(b.target) == pc, "wrong GLOB_DAT slot");
    }

    struct Tree final : content::Tree {
        std::vector<content::Entry> list(std::string_view) const override { return {}; }
        std::optional<content::Entry> stat(std::string_view path) const override {
            check(path == "x", "stream path");
            return content::Entry{"x", 2};
        }
        content::Bytes read(std::string_view path, uint64_t at, size_t n) const override {
            check(path == "x" && !at && n == 2, "stream read range");
            return {7, 8};
        }
    } tree;
    services::GuestFiles files(tree);
    services::ScopedEqueue queues;
    services::ScopedApr apr(files, &queues);
    engine->map(scoped_errno_address, page, 6);
    auto apr_call = [&](std::string_view nid, cpu::Registers regs) {
        auto b = seed;
        b.symbol = std::string(nid) + "#A#B";
        b.required = {"libkernel.prx", 0x209, "257/1", SymbolKind::function, b.symbol};
        const auto it = std::ranges::find(fallback_offers, nid, &FallbackOffer::nid);
        check(it != fallback_offers.end(), "missing APR offer");
        b.value = fallback_base + 2 * (it - fallback_offers.begin());
        b.selected = Provider{b.required, ProviderSource::runtime, b.value};
        return fallback_dispatch(kernel, engine->memory(), b.value, b, regs, nullptr, engine.get(),
                                 0, nullptr, 0, nullptr, &apr, &queues);
    };
    const auto err = apr_call("9BcDykPmo1I", {});
    check(err == scoped_errno_address && !load<uint32_t>(*engine, err), "initial errno");
    check(apr_call("WvEu7yl3Ivg", {.rdi = 7, .rsi = output}) == UINT32_MAX &&
          load<uint32_t>(*engine, err) == 45, "APR errno");
    check(!apr_call("WT-5NKy42fw", {.rdi = slots, .rdx = output}) &&
          load<uint32_t>(*engine, err) == 45, "success cleared errno");
    services::NativeLibc libc;
    libc.preopen(token, {1, 2, 3, 4});
    auto binding = [&](std::string_view nid) -> const loader::Binding& {
        for (const auto& b : plan.bindings)
            if (b.symbol.starts_with(nid)) return *startup.targets.at(load<uint64_t>(*engine, b.target));
        throw std::runtime_error("missing scoped binding");
    };
    auto constructor = binding("8aI7R7WaOlc");
    auto construct = [&] {
        return dispatch_scoped(*engine, libc, constructor, constructor.value, {.rdi = slots + 3000});
    };
    engine->write(slots + 3016, std::array<uint8_t,8>{1});
    check(!construct() && !load<uint64_t>(*engine, slots + 3016), "AMPR constructor");
    // Round-trip a native record through the two providers and real guest memory.
    auto ampr_call = [&](std::string_view nid, cpu::Registers regs) {
        const auto& b = binding(nid);
        return dispatch_scoped(*engine, libc, b, b.value, regs);
    };
    constexpr uint64_t obj = slots + 3000, cmd = slots + 3056, path = slots + 3104;
    constexpr uint64_t path_ptr = slots + 3120, dest = slots + 3136, ticket = slots + 3168;
    engine->write(path, std::array<uint8_t,8>{'/', 'a', 'p', 'p', '0', '/', 'x', 0});
    engine->write(path_ptr, std::bit_cast<std::array<uint8_t,8>>(path));
    engine->write(dest, std::array<uint8_t,4>{1,2,3,4});
    engine->write(ticket+16, std::array<uint8_t,8>{});
    check(!apr_call("WT-5NKy42fw", {.rdi=path_ptr, .rsi=1, .rdx=ticket+4}), "resolve AMPR input");
    check(!ampr_call("N-FSPA4S3nI", {.rdi=obj, .rsi=cmd, .rdx=24}) &&
          !ampr_call("mQ16-QdKv7k", {.rsp=ticket+8, .rdi=obj, .rcx=load<uint32_t>(*engine,ticket+4),
                                     .r8=dest, .r9=4}), "record AMPR read");
    check(!apr_call("qvMUCyyaCSI", {.rdi=obj, .rdx=ticket}) &&
          load<uint32_t>(*engine,ticket) == 1 && !apr_call("rqwFKI4PAiM", {.rdi=1}) &&
          load<uint32_t>(*engine,dest) == 0x807, "APR read and EOF fill");
    constexpr uint64_t eq = slots + 3200, event = slots + 3232, batch = slots + 3300;
    check(!apr_call("D0OdFMjp46I", {.rdi=eq, .rsi=path}), "create completion queue");
    const auto handle = load<uint64_t>(*engine,eq);
    check(handle && !apr_call("bBfz7kMF2Ho", {.rdi=handle, .rsi=42, .rdx=99}), "register AMPR");
    // libSceAgcDriver/Eq/src/Event.cpp registers a separate graphics filter.
    // An opaque tag and a matching AMPR ident must not generate a completion.
    constexpr std::string_view agc_nid = "w2rJhmD+dsE";
    const auto driver = std::ranges::find(actual.native_dependencies, "libSceAgcDriver.prx",
                                          &NativeDependency::dependency);
    check(driver != actual.native_dependencies.end() &&
          std::ranges::count(driver->exports, agc_nid, &NativeExport::nid) == 1, "AGC event export");
    // Disabled registration leaves owner words untouched and reports zero
    // bytes for the separate memory requirements query.
    struct Registration { const char* nid; unsigned offset; const char* error; };
    constexpr Registration registrations[]{
        {"X-Nm5KLREeg", 216, "invalid_register_owner_output"},
        {"F0ZXt5q0ZTA", 82, "invalid_default_owner_output"},
        {"uJziRsODk1c", 84, "invalid_max_name_length_output"},
        {"AOLcoIkQDgM", 74, "registration_output_unwritable"}
    };
    auto driver_binding = [&](std::string_view nid) {
        const auto symbol = std::ranges::find(driver->exports, nid, &NativeExport::nid);
        check(symbol != driver->exports.end() && symbol->kind == SymbolKind::function &&
              std::ranges::count(driver->exports, nid, &NativeExport::nid) == 1, "AGC registration export");
        auto b = seed;
        b.symbol = std::string(nid) + "#a#Y";
        b.target = slots + 4080;
        b.required = {"libSceAgcDriver.prx", 0x209, "257/1", SymbolKind::function, b.symbol};
        b.value = symbol->address;
        b.selected = Provider{b.required, ProviderSource::runtime, b.value};
        return b;
    };
    auto local_indices = [&](Binding& b, auto accepts) {
        const auto saved = b;
        for (auto suffix : {"#A#B", "#a#Y", "#9#z", "#-#+", "#!#Y", "#A#?"}) {
            b.symbol = b.symbol.substr(0, 11) + suffix;
            b.required.identifier = b.selected->identity.identifier = b.symbol;
            for (auto type : {1, 6, 7, 8}) {
                b.type = type;
                const bool valid = type != 8 && suffix[1] != '!' && suffix[3] != '?';
                check(accepts() == valid, "scoped binding local index or relocation validation");
            }
        }
        b = saved;
        b.selected->identity.identifier = b.symbol.substr(0, 11) + "#A#B";
        check(!accepts(), "mismatched scoped identity");
        b = saved;
        b.target = 0;
        check(!accepts(), "missing scoped relocation target");
        b = saved;
    };
    auto primary = [&]<const auto& Nid>() {
        constexpr auto slot = std::ranges::find(adapters, Nid, &Adapter::nid);
        auto b = seed;
        b.symbol = std::string(Nid) + "#a#Y";
        b.target = slots + 4080;
        b.required = {std::string(slot->module) + ".prx", 0x209, "257/1", SymbolKind::function, b.symbol};
        b.value = slot->trap;
        b.selected = Provider{b.required, ProviderSource::runtime, b.value};
        auto matches = [&] { return scoped_primary_binding<Nid>(b, b.value); };
        check(matches() && !slot->matches(b, b.value), "scoped and staged primary index rules");
        local_indices(b, matches);
        auto valid = b;
        b.value = b.selected->address = slot->trap + 2;
        check(!matches(), "wrong primary trap");
        b = valid;
        b.required.module = b.selected->identity.module = "other.prx";
        check(!matches(), "wrong primary module");
        b = valid;
        b.selected->source = ProviderSource::guest;
        check(!matches(), "wrong primary source");
    };
    primary.operator()<services::direct_map_nid>();
    primary.operator()<services::thread_pad_construct_nid>();
    primary.operator()<services::thread_pad_launch_nid>();
    primary.operator()<services::thread_pad_release_nid>();
    primary.operator()<services::thread_pad_destroy_nid>();
    primary.operator()<services::thread_join_nid>();
    primary.operator()<services::save_dialog_initialize_nid>();
    primary.operator()<services::save_dialog_update_nid>();
    for (auto nid : multi_submit_nids) {
        auto b = driver_binding(nid);
        check(checked_fallback_offer(b.value, b).nid == nid, "multi-submit binding");
        local_indices(b, [&] { return scoped_driver_binding(b, b.value, nid); });
        b.selected->identity.abi = 0x208;
        stops("invalid_fallback_binding", [&] { checked_fallback_offer(b.value, b); });
    }
    for (const auto& [nid, offset, error] : registrations) {
        auto b = driver_binding(nid);
        check(b.value == user_trap + offset, "AGC registration trap");
        constexpr auto tail = slots + 4096 - 8;
        const auto saved = load<uint64_t>(*engine, tail);
        engine->write(tail, std::bit_cast<std::array<uint8_t, 8>>(UINT64_MAX));
        const bool query = offset == 74;
        // The owner name is optional and must not be dereferenced.
        cpu::Registers args{.rdi=query ? tail : tail + 4, .rsi=query ? 128u : UINT64_MAX, .rdx=64};
        auto invoke = [&] { return scoped_driver_registration(b, b.value, engine->memory(), args); };
        b.required.module = "libSceAgc.prx";
        check(!invoke(), "driver registration accepted wrong module");
        b.required = b.selected->identity;
        b.selected->address = b.value += 2;
        check(!invoke(), "driver registration accepted wrong trap");
        b.selected->address = b.value = user_trap + offset;
        if (offset == 216) local_indices(b, [&] { return invoke().has_value(); });
        ++args.rdi;
        stops(error, invoke);
        --args.rdi;
        if (query) {
            ++args.rdx;
            stops("unsupported_registration_query", invoke);
            --args.rdx;
        }
        check(load<uint64_t>(*engine, tail) == UINT64_MAX, "rejected AGC registration changed output");
        check(invoke() == 0x8a6c9018u && load<uint64_t>(*engine, tail) == (query ? 0 : UINT64_MAX),
              "incorrect AGC registration status or output");
        engine->write(tail, std::bit_cast<std::array<uint8_t, 8>>(saved));
    }
    {
        auto b = driver_binding("W5z4eZrjEas");
        const auto index = scoped_additional_index(b, b.value);
        check(index && services::progression_imports.at(*index).nid == "W5z4eZrjEas" &&
              !scoped_additional_index(b, b.value + 2), "AGC resource registration binding");
        local_indices(b, [&] { return scoped_additional_index(b, b.value).has_value(); });
        b.required.module = b.selected->identity.module = "libSceAgc.prx";
        check(!scoped_additional_index(b, b.value), "wrong module for resource registration");
    }
    const auto agc_module = std::ranges::find(actual.native_dependencies, "libSceAgc.prx",
                                              &NativeDependency::dependency);
    check(agc_module != actual.native_dependencies.end(), "missing scoped AGC");
    auto check_record_offer = [&](std::string_view nid) {
        const auto symbol = std::ranges::find(agc_module->exports, nid, &NativeExport::nid);
        check(symbol != agc_module->exports.end() && symbol->kind == SymbolKind::function &&
              std::ranges::count(agc_module->exports, nid, &NativeExport::nid) == 1,
              "AGC record export must be unique");
        auto binding = seed;
        binding.symbol = std::string(nid) + "#A#B";
        binding.required = {"libSceAgc.prx", 0x209, "257/1", SymbolKind::function, binding.symbol};
        binding.value = symbol->address;
        binding.selected = Provider{binding.required, ProviderSource::runtime, binding.value};
        check(checked_fallback_offer(binding.value, binding).nid == nid, "AGC record binding");
        binding.selected->identity.module = "libSceAgcDriver.prx";
        stops("invalid_fallback_binding", [&] { checked_fallback_offer(binding.value, binding); });
    };
    for (auto nid : services::agc_state_nids) check_record_offer(nid);
    for (auto nid : scoped_dma_nids) check_record_offer(nid);
    for (auto nid : scoped_record_nids) check_record_offer(nid);
    for (auto nid : scoped_index_nids) check_record_offer(nid);
    for (auto nid : std::span(scoped_register_nids).subspan(1)) check_record_offer(nid);
    for (auto nid : scoped_copy_nids) check_record_offer(nid);
    for (auto nid : scoped_flow_nids) check_record_offer(nid);
    for (auto nid : scoped_agc_atomic_nids) check_record_offer(nid);
    for (auto nid : scoped_info_nids) check_record_offer(nid);
    check_record_offer(acb_flip_nid);
    check_record_offer(scoped_prim_nids[1]);
    for (auto nid : scoped_interp_nids) check_record_offer(nid);
    for (auto nid : scoped_target_nids) check_record_offer(nid);
    const auto compute = std::ranges::find(driver->exports, submit_acb_nid, &NativeExport::nid);
    check(compute != driver->exports.end() && compute->kind == SymbolKind::function &&
          compute->address == submit_acb_trap && compute->address < fallback_end,
          "AGC compute queue fallback");
    const auto offer = std::ranges::find(driver->exports, agc_nid, &NativeExport::nid);
    check(offer->kind == SymbolKind::function && offer->address >= fallback_base &&
          offer->address < fallback_end, "AGC event fallback");
    auto agc_event = seed;
    agc_event.symbol = std::string(agc_nid) + "#A#B";
    agc_event.required = {"libSceAgcDriver.prx", 0x209, "257/1", SymbolKind::function, agc_event.symbol};
    agc_event.value = offer->address;
    agc_event.selected = Provider{agc_event.required, ProviderSource::runtime, agc_event.value};
    auto add_graphics = [&](uint64_t queue, uint64_t id, uint64_t tag = 0) {
        return fallback_dispatch(kernel, engine->memory(), agc_event.value, agc_event,
                                 {.rdi=queue, .rsi=id, .rdx=tag}, nullptr, nullptr,
                                 0, nullptr, 0, nullptr, nullptr, &queues);
    };
    stops("missing_fallback_context", [&] {
        fallback_dispatch(kernel, engine->memory(), agc_event.value, agc_event, {.rdi=handle});
    });
    agc_event.required.module = agc_event.selected->identity.module = "libkernel.prx";
    stops("invalid_fallback_binding", [&] { add_graphics(handle, 0); });
    agc_event.required.module = agc_event.selected->identity.module = "libSceAgcDriver.prx";
    stops("invalid_agc_event_id", [&] { add_graphics(handle, UINT32_MAX); });
    stops("invalid_agc_equeue", [&] { add_graphics(0, 0); });
    stops("invalid_agc_equeue", [&] { add_graphics(uint32_t(handle), 0); });
    check(!add_graphics(handle, 0) && !add_graphics(handle, 0x20, UINT64_MAX) &&
          !add_graphics(handle, 42) && !add_graphics(handle, 0x10000002aull, 17) &&
          !queues.can_resume(handle), "graphics registration woke waiter");
    engine->write(eq + 12, std::array<uint8_t, 4>{});
    check(apr_call("fzyMKs9kim0", {.rdi=handle, .rsi=event, .rdx=1, .rcx=eq+8, .r8=eq+12}) ==
          0x8002003c && !load<uint32_t>(*engine, eq+8), "spurious graphics completion");
    engine->write(dest, std::array<uint8_t,4>{9,9,9,9});
    constexpr auto fence = dest + 8;
    engine->write(fence, std::array<uint8_t,8>{});
    check(!ampr_call("N-FSPA4S3nI", {.rdi=obj, .rsi=batch, .rdx=92}) &&
          !ampr_call("mQ16-QdKv7k", {.rsp=ticket+8, .rdi=obj, .rcx=load<uint32_t>(*engine,ticket+4),
                                     .r8=dest, .r9=4}) &&
          !services::Batch4::record(services::Batch4::WriteAddress, engine->memory(),
                                    {.rdi=obj, .rsi=fence, .rdx=4}) &&
          !load<uint64_t>(*engine, fence) &&
          !ampr_call("o67gODLFpls", {.rdi=obj, .rsi=handle, .rdx=42, .rcx=77}), "record completion");
    check(!apr_call("eE4Szl8sil8", {.rdi=obj}) &&
          load<uint64_t>(*engine, fence)==4 &&
          !apr_call("fzyMKs9kim0", {.rdi=handle, .rsi=event, .rdx=1, .rcx=eq+8}) &&
          load<uint32_t>(*engine,eq+8)==1 && load<uint32_t>(*engine,dest)==0x807 &&
          load<uint64_t>(*engine,event)==42 && load<uint64_t>(*engine,event+16)==77 &&
          load<uint64_t>(*engine,event+24)==99, "read, write fence and deliver completion");
    // Three distinct graphics IDs and one AMPR registration already occupy slots.
    for (unsigned i = 0; i < 1020; ++i)
        check(!add_graphics(handle, 100 + i), "graphics queue filled early");
    check(!add_graphics(handle, 42, 7), "duplicate graphics registration at capacity");
    stops("agc_equeue_limit", [&] { add_graphics(handle, INT32_MAX); });
    check(!queues.can_resume(handle) && !apr_call("jpFjmgAC5AE", {.rdi=handle}), "close completion queue");
    stops("invalid_agc_equeue", [&] { add_graphics(handle, 0); });
    constructor.required.version = constructor.selected->identity.version = "256/1";
    stops("invalid_scoped_call", construct);
    check(apr_call("eE4Szl8sil8", {}) == UINT32_MAX &&
          load<uint32_t>(*engine, err) == 22, "APR submission errno");
    struct LocalTree : content::Tree {
        std::vector<content::Entry> list(std::string_view) const override { return {}; }
        std::optional<content::Entry> stat(std::string_view) const override { return {}; }
        content::Bytes read(std::string_view, uint64_t, size_t) const override {
            throw std::logic_error("unexpected PlayGo data");
        }
    } local;
    services::ScopedPlayGo playgo(local);
    check(!playgo.load(131), "PlayGo module load");
    auto init_call = binding("ts6GlZOKRrE");
    const auto initialize = [&] {
        return dispatch_scoped(*engine, libc, init_call, init_call.value, {.rdi = slots+2304},
                               &files, nullptr, &playgo);
    };
    check(!initialize(), "PlayGo initialize");
    init_call.required.version = init_call.selected->identity.version = "257/1";
    stops("invalid_scoped_call", initialize);
    services::ScopedDialogs dialogs;
    auto save_dialog = [&](std::string_view id) { return dialogs.save(id, true); };
    stops("save_dialog_not_loaded", [&] { dialogs.save("s9e3+YpRnzw", false); });
    check(!save_dialog("KK3Bdg1RWK0") && save_dialog("YuH2FA7azqQ") == 0x80b80003 &&
          !save_dialog("s9e3+YpRnzw") && dialogs.save_initialized() &&
          save_dialog("s9e3+YpRnzw") == 0x80b80004 && save_dialog("KK3Bdg1RWK0") == 1,
          "scoped save dialog initialization");
    stops("unsupported_save_dialog", [&] { save_dialog("unknown"); });
    check(!save_dialog("YuH2FA7azqQ") && !save_dialog("KK3Bdg1RWK0") &&
          !save_dialog("s9e3+YpRnzw"), "scoped save dialog reinitialize");
    dialogs.reset_save();
    check(!dialogs.save_initialized(), "save dialog unload");
    auto dialog = [&](std::string_view nid, uint64_t param = 0) {
        const auto& b = binding(nid);
        return dispatch_scoped(*engine, libc, b, b.value, {.rdi = param}, &files, nullptr, nullptr, &dialogs);
    };
    const auto [start_msg, status_msg, stop_msg, open_msg, result_msg] = services::scoped_msg_nids;
    stops("message_dialog_not_loaded", [&] { dialog(start_msg); });
    check(!dialogs.dispatch(services::common_dialog_initialize_nid, engine->memory(), 0) &&
          dialogs.dispatch(services::common_dialog_initialize_nid, engine->memory(), 0) == 0x80b80002 &&
          !dialog(services::common_used_nid), "offline common dialog");
    check(!dialogs.load() && !dialog(status_msg) && !dialog(start_msg) && dialog(status_msg) == 1 &&
          dialog(start_msg) == 0x80b80004 && !dialog(stop_msg) && dialog(stop_msg) == 0x80b80003,
          "native message dialog lifecycle");
    constexpr uint64_t args = slots+2500, msg = args+96, chars = msg+16, result = chars+32;
    engine->write(args+56, std::array<uint8_t,4>{1});
    engine->write(args+64, std::bit_cast<std::array<uint8_t,8>>(msg));
    engine->write(msg+8, std::bit_cast<std::array<uint8_t,8>>(chars));
    engine->write(chars, std::array<uint8_t,3>{'o','k',0});
    check(!dialog(start_msg) && dialog(result_msg, result) == 0x80b80005, "premature result");
    for (uint8_t button : {1,3,4}) {
        engine->write(msg, std::array<uint8_t,4>{button});
        stops("message_dialog_requires_choice", [&] { dialog(open_msg, args); });
        check(dialog(status_msg) == 1, "choice consumed");
    }
    engine->write(msg, std::array<uint8_t,4>{});
    stops("message_dialog_read_denied", [&] { dialog(open_msg, UINT64_MAX); });
    check(!dialog(open_msg, args) && dialog(status_msg) == 3 &&
          dialog(result_msg, UINT64_MAX) == 0x80b8000d && !dialog(result_msg, result) &&
          load<uint32_t>(*engine, result+8) == 1 && !dialog(stop_msg) && !dialog(status_msg),
          "single-button notice");
    services::ScopedAppContent app;
    auto content_call = [&](std::string_view nid, cpu::Registers regs) {
        const auto& b = binding(nid);
        return dispatch_scoped(*engine, libc, b, b.value, regs, &files, &app);
    };
    const auto [init, mount] = services::scoped_app_content_nids;
    stops("app_content_module_not_loaded", [&] { content_call(init, {}); });
    check(!app.load(180) && !content_call(init, {.rdi = slots+2048, .rsi = slots+2112}) &&
          !content_call(mount, {.rdi = 1, .rsi = slots+2176}) && app.path() == "/temp0",
          "scoped AppContent lifecycle");
    auto call = [&](std::string_view nid, cpu::Registers regs) {
        const auto& b = binding(nid);
        return dispatch_scoped(*engine, libc, b, b.value, regs, &files);
    };
    const cpu::Registers read{.rdi = output, .rsi = 2, .rdx = 2, .rcx = token};
    auto tell = [&] { return call("Qazy8LmXTvw", {.rdi = token}); };
    using Page = std::array<uint8_t, 4096>;
    const auto before = load<Page>(*engine, slots);
    auto unchanged = [&] {
        check(tell() == 0 && load<Page>(*engine, slots) == before, "mutated rejected call");
    };
    auto terminal = [&](std::string_view nid, std::string_view reason) {
        const auto& b = binding(nid);
        check(std::ranges::any_of(scoped_calls, [&](auto c) { return c.pc == b.value && c.terminal; }),
              "unmarked terminal");
        stops(reason, [&] { call(nid, read); });
        unchanged();
    };
    terminal("L1SBTkC+Cvw", "guest_libc_abort");
    terminal("zr094EQ39Ww", "unsupported_libc_cxa_pure_virtual");
    terminal("tyHd3P7oDrU", "unsupported_libc_exception_doraise");
    terminal("XwLA5cTHjt4", "unsupported_libc_gxx_personality_v0");
    terminal("lKEN2IebgJ0", "unsupported_libc_longjmp");
    terminal("-QgqOT5u2Vk", "guest_assert_failed return_pc=unavailable");
    terminal("W0j6vCxh9Pc", "guest_throw_cpp_error return_pc=unavailable error=" + std::to_string(int32_t(output)));
    stops("missing_scoped_schedule", [&] { call("L7f7zYwBvZA", read); });
    unchanged();

    const auto& valid = binding("lbB+UlZqVG0");
    auto reject = [&](auto change) {
        auto b = valid;
        auto pc = b.value;
        change(b, pc);
        stops("invalid_scoped_call", [&] { dispatch_scoped(*engine, libc, b, pc, read); });
        unchanged();
    };
    reject([](auto&, auto& pc) { ++pc; });
    reject([](auto& b, auto&) { b.target += 8; });
    reject([](auto& b, auto&) { b.target = 0; });
    reject([](auto& b, auto&) { ++b.value; });
    reject([](auto& b, auto&) { b.type = 8; });
    reject([](auto& b, auto&) { b.addend = 1; });
    reject([](auto& b, auto&) { b.deferred = true; });
    reject([](auto& b, auto&) { b.selected->source = loader::ProviderSource::guest; });
    reject([](auto& b, auto&) { ++b.selected->address; });
    reject([](auto& b, auto&) { b.selected->identity.module = "libkernel.prx"; });
    reject([](auto& b, auto&) { b.selected->identity.kind = loader::SymbolKind::data; });
    reject([](auto& b, auto&) { b.required.module = "libkernel.prx"; });
    reject([](auto& b, auto&) { b.required.kind = loader::SymbolKind::data; });
    reject([](auto& b, auto&) { b.required.version = "257/2"; });
    reject([](auto& b, auto&) { b.required.abi = 0; });
    reject([](auto& b, auto&) { b.required.identifier.back() = 'C'; });
    for (auto pos : {12, 14}) {
        reject([&](auto& b, auto&) {
            b.symbol[pos] = '/';
            b.required.identifier = b.selected->identity.identifier = b.symbol;
        });
    }

    check(call("lbB+UlZqVG0", read) == 2 && tell() == 4, "scoped fread");
    check(load<uint32_t>(*engine, output) == 0x04030201, "scoped read destination");
    check(call("uodLYyUip20", {.rdi = token}) == 0, "scoped fclose");
    check(call("449uAhTZ1oc", {.rdi = model}) == 0, "unexpected representative");
    engine->write(model + 0xc8, std::array<uint8_t, 1>{1});
    check(call("449uAhTZ1oc", {.rdi = model}) == 1, "missing representative");
    engine->write(output, std::array<uint8_t, 11>{'/', 'a','p','p','0','/','x',0,'r','b',0});
    const auto opened = files.dispatch("xeYO4u7uyJ0", engine->memory(), {.rdi = output, .rsi = output + 8});
    check(opened && call(services::fread_nid, {.rdi = output, .rsi = 1, .rdx = 2, .rcx = opened}) == 2 &&
          load<uint16_t>(*engine, output) == 0x0807 && call(services::ftell_nid, {.rdi = opened}) == 2 &&
          call(services::fclose_nid, {.rdi = opened}) == 0 && !files.owns_stream(opened), "primary stream routing");
    check(!engine->began_execution(), "unexpected guest execution");
    return 0;
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
