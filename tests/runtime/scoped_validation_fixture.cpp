#include "scoped_entry_fixture.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string_view>

namespace {
using scoped_fixture::Elf;

enum class Plugin { guest, other, importer, support, platform, dialogs, network };
constexpr uint32_t support_log = 0x4120;
bool scalar_mode(std::string_view mode) {
    return mode == "scalar-ready" || mode == "scalar-mixed" || mode == "scalar-refused";
}
bool lookup_mode(std::string_view mode) {
    return mode == "lookup-optional" || mode == "lookup-required";
}
bool libc_mode(std::string_view mode) {
    return mode == "libc-detach" || mode == "libc-assert" || mode == "libc-throw";
}

Elf plugin(Plugin kind = Plugin::guest) {
    Elf elf(0xfe18);
    elf.segment(1, 5, 0x1000, 4096, 4096);
    elf.segment(1, 6, 0x4000, 256, 256);
    elf.segment(1, 0, 0x4100, 0, 3840);
    elf.segment(1, 4, 0x7000, 0x4000, 0x4000);
    const bool importer = kind == Plugin::importer, support = kind == Plugin::support;
    uint32_t length = 1;
    auto text = [&](std::string_view value) {
        const auto offset = length;
        std::memcpy(elf.bytes.data() + 0x7000 + offset, value.data(), value.size());
        length += value.size() + 1;
        return offset;
    };
    const auto name = text(support ? "inner" : kind == Plugin::other ? "other" : "guest");
    // tools/import_trace.py nid("guestValue") with the defining library's IDs.
    elf.put(0x7418, text(support ? "AccessInner#A#A" : "ck9e4jAO4aQ#A#A"));
    elf.put(0x741c, 0x10012u);
    elf.put(0x7420, 0x1100ull);
    elf.put(0x7800, 1u);
    elf.put(0x7804, 3u);
    const bool network = kind == Plugin::network;
    const bool platform = kind == Plugin::platform, dialogs = kind == Plugin::dialogs;
    const std::string dependency = importer ? "inner" : platform ? "libSceRemoteplay" :
                                   dialogs ? "libSceVrSetupDialog" : network ? "libSceNet" : "libkernel";
    const auto module = text(dependency);
    const auto path = text(dependency + ".prx");
    elf.put(0x7430, text(importer ? "AccessInner#B#B" : platform ? "g3PNjYKWqnQ#B#B" :
                         dialogs ? "KHfpjj9Pucg#B#B" : network ? "Rbvt+5Y2iEw#B#B" : "BNowx2l588E#B#B"));
    elf.bytes[0x7434] = 0x12;
    elf.put(0x8800, std::array<uint64_t, 12>{
        0x4000, 8, 0x4010, 0x4030, 8, 0x1280, 0x4038, 8, 0x12a0, 0x4040, 8, 0x12c0});
    elf.put(0x8900, std::array<uint64_t, 3>{0x4020, (2ull << 32) | 7, 0});
    // Exercise qualified but unreferenced declarations alongside a shared import.
    std::vector<uint64_t> unused;
    if (dialogs) {
        uint64_t id = 2;
        for (std::string lib : {"libSceUserService", "libSceCommonDialog"}) {
            const uint64_t offset = (id++ << 48) + text(lib);
            unused.insert(unused.end(), {1, text(lib + ".prx"), 0x61000045, offset + (257ull << 32),
                                         0x61000049, offset + (1ull << 32)});
        }
    }
    std::vector<uint64_t> tags{
        0x61000043, (257ull << 32) + name, 0x61000047, (1ull << 32) + name,
        1, path, 0x61000045, (0x10101ull << 32) + module, 0x61000049, (0x10001ull << 32) + module,
        23, 0x8900, 2, 24, 20, 7,
        12, 0x1200, 13, 0x1240, 5, 0x7000, 10, length, 6, 0x7400, 11, 24, 4, 0x7800,
        25, 0x4030, 27, 8, 26, 0x4038, 28, 16,
        7, 0x8800, 8, 96, 9, 24, 0, 0};
    tags.insert(tags.end()-2, unused.begin(), unused.end());
    const auto bytes = tags.size() * sizeof(uint64_t);
    std::memcpy(elf.bytes.data() + 0x8000, tags.data(), bytes);
    elf.segment(2, 0, 0x8000, bytes, bytes);

    // Each routine appends a digit to the caller's event log. Initialization
    // increments a private counter even on failure, exposing partial rollback.
    int pc = 0x1200;
    auto emit = [&](std::initializer_list<uint8_t> code) {
        std::copy(code.begin(), code.end(), elf.bytes.begin() + pc);
        pc += code.size();
    };
    auto count = [&] {
        emit({0x48, 0x8b, 0x05}); // mov rax,[relocated local pointer]
        elf.put(pc, int32_t(0x4000 - pc - 4));
        pc += 4;
    };
    auto append = [&](uint8_t digit) {
        emit({0x6b, 0x06, 10, 0x83, 0xc0, digit, 0x89, 0x06}); // *args = *args * 10 + digit
    };
    // The support PRX receives no module arguments. Its event log lives
    // in the main image so an unwound load leaves an observable record.
    auto support_args = [&] {
        if (!support) return;
        emit({0xbe}); // mov esi, address of main's log
        elf.put(pc, 0x800000u + support_log);
        pc += 4;
    };
    // A module may tail-call a non-null entry override. Never pass the
    // loader's argument buffer as a function in the third register.
    if (kind == Plugin::guest) emit({0x48, 0x85, 0xd2, 0x74, 2, 0xff, 0xe2}); // test rdx,rdx; jz +2; jmp rdx
    // Nested guest export or kernel service, before publication.
    emit({0x56, 0xff, 0x15});
    elf.put(pc, int32_t(0x4020 - pc - 4));
    pc += 4;
    emit({0x5e});
    // The relocated support function must observe both of its initializers.
    if (importer) emit({0x83, 0xf8, 14, 0x74, 1, 0xcc});
    // Remote Play was initialized in the caller. DT_INIT must observe
    // that same session and write disconnected (0) to the event log.
    if (network) emit({0x3d, 0, 4, 0, 0, 0x74, 1, 0xcc}); // ntohs(4) during DT_INIT
    if (platform) emit({0x85, 0xc0, 0x74, 1, 0xcc});
    if (dialogs) emit({0x83, 0xf8, 3, 0x74, 1, 0xcc}); // same finished VR setup as the caller
    support_args();
    count();
    emit({0xff, 0x00, 0x8b, 0x06, 0x85, 0xc0, 0x79, 1, 0xc3}); // return a negative argument
    append(1);
    emit({0x31, 0xc0, 0xc3});
    pc = 0x1100;
    support_args();
    append(2);
    count();
    emit({0x8b, 0x00}); // private lifecycle counter
    if (kind == Plugin::other) emit({0x83, 0xc0, 10}); // same export, distinct implementation
    emit({0xc3});
    pc = 0x1240;
    count();
    // INIT, init array, then the two fini array elements in reverse.
    emit({0x81, 0x38});
    elf.put(pc, 1465u);
    pc += 4;
    emit({0x74, 6, 0xb8, 0xff, 0xff, 0xff, 0xff, 0xc3});
    support_args();
    append(3);
    emit({0x31, 0xc0, 0xc3});
    for (uint8_t i = 0; i < 3; ++i) {
        pc = 0x1280 + i * 32;
        count();
        emit({0x6b, 0x08, 10, 0x83, 0xc1, uint8_t(4 + i), 0x89, 0x08, 0xc3});
    }
    return elf;
}

// The loader places both PRXs in this transitive eboot -> outer -> inner chain.
Elf dependency(bool outer, bool heap = false) {
    Elf elf(0xfe18);
    constexpr uint64_t function = 0x1100, init = 0x1200, array_init = 0x1240;
    constexpr uint64_t state = 0x4100, array = 0x4200, index = 0x4300;
    elf.segment(1, 5, 0x1000, 4096, 4096);
    elf.segment(1, 6, 0x4000, 4096, 4096);
    elf.segment(1, 4, 0x7000, 0x4000, 0x4000);
    uint32_t length = 1;
    auto text = [&](std::string s) {
        const auto offset = length;
        std::memcpy(elf.bytes.data() + 0x7000 + length, s.c_str(), s.size() + 1);
        length += s.size() + 1;
        return offset;
    };
    const auto name = text(outer ? "outer" : "inner");
    std::vector<uint64_t> tags{
        0x61000043, (257ull << 32) + name, 0x61000047, (1ull << 32) + name, 12, init,
        7, 0x8800, 8, 24, 9, 24};
    elf.put(0x7418, text(outer ? "AccessOuter#A#A" : "AccessInner#A#A"));
    elf.put(0x741c, 0x10012u); // defined global function
    elf.put(0x7420, function);
    elf.put(0x7800, 1u);
    elf.put(0x7804, outer ? 6u : 2u);

    auto pc = init;
    auto emit = [&](std::initializer_list<uint8_t> code) {
        std::copy(code.begin(), code.end(), elf.bytes.begin() + pc);
        pc += code.size();
    };
    auto rip = [&](std::initializer_list<uint8_t> code, uint64_t target) {
        emit(code);
        elf.put(pc, int32_t(target) - int32_t(pc + 4));
        pc += 4;
    };
    if (outer) {
        auto request = [&](uint64_t id, std::string module, std::string symbol) {
            const auto offset = text(module);
            tags.insert(tags.end(), {1, text(module + ".prx"), 0x61000045, (id << 48) + (257ull << 32) + offset,
                                     0x61000049, (id << 48) + (1ull << 32) + offset});
            elf.put(0x7400 + (id + 1) * 24, text(symbol));
            elf.bytes[0x7404 + (id + 1) * 24] = 0x12;
            elf.put(0x9000 + (id - 1) * 24, 0x4000 + (id - 1) * 8);
            elf.put(0x9008 + (id - 1) * 24, ((id + 1) << 32) | 7);
        };
        request(1, "inner", "AccessInner#B#B");
        request(2, "libc", heap ? "gQX+4GDQjpM#C#C" : "8G2LB+A3rzg#C#C");
        request(3, "libkernel", "vNe1w4diLCs#D#D");
        // A selected defaults service displaces outer's first RX page.
        request(4, "libSceAgc", "2JtWUUiYBXs#E#E");
        tags.insert(tags.end(), {23, 0x9000, 2, 96, 20, 7});
        // Placing RX just after the defaults bank would put this BSS page
        // in the packed main and outer TLS templates immediately below FS.
        const auto ph = 64 + elf.bytes[56] * 56;
        elf.segment(1, 6, 0, 0, 4096);
        elf.put(ph + 16, 0x5ffff000ull - (0x51030000 - 0x1000));
        elf.segment(7, 4, 0x4400, 8, 16);
        elf.put(0x4400, 19ull);
        elf.put(0x4408, 99ull); // outside the template
        elf.put(0x8800, std::array<uint64_t, 3>{index, 16, 0});

        // Snapshot inner's export during outer's DT_INIT, once.
        emit({0x53});
        rip({0x48, 0x8d, 0x3d}, index);
        rip({0xff, 0x15}, 0x4010); // resolve outer TLS before the main CRT
        if (heap) {
            emit({0xbf, 4, 0, 0, 0});
            rip({0xff, 0x15}, 0x4008); // malloc before main CRT
            emit({0x8b, 0x00}); // read the initialized word through the returned pointer
            rip({0x89, 0x05}, state);
        }
        rip({0xff, 0x15}, 0x4000);
        rip({0x01, 0x05}, state); // add [state],eax
        emit({0x5b, 0x31, 0xc0, 0xc3});
        pc = function;
        emit({0x53, 0x31, 0xff});
        if (!heap) rip({0xff, 0x15}, 0x4008); // atexit(nullptr) from a PRX
        rip({0x48, 0x8d, 0x3d}, index);
        rip({0xff, 0x15}, 0x4010); // __tls_get_addr
        emit({0x48, 0x8b, 0x10, 0x48, 0x8b, 0x48, 8, 0x5b}); // rdx=tdata, rcx=tbss
    } else {
        tags.insert(tags.end(), {25, array, 27, 8});
        elf.put(0x8800, std::array<uint64_t, 3>{array, 8, array_init});
        // Only DT_INIT followed by the relocated array entry produces 12.
        rip({0xff, 0x05}, state); // inc [state]
        emit({0x31, 0xc0, 0xc3});
        pc = array_init;
        rip({0x8b, 0x05}, state);
        emit({0x6b, 0xc0, 10, 0x83, 0xc0, 2}); // eax = eax * 10 + 2
        rip({0x89, 0x05}, state);
        emit({0x31, 0xc0, 0xc3});
        pc = function;
    }
    rip({0x8b, 0x05}, state);
    emit({0xc3});
    tags.insert(tags.end(), {5, 0x7000, 10, length, 6, 0x7400, 11, 24, 4, 0x7800, 0, 0});
    const auto size = tags.size() * sizeof(uint64_t);
    std::memcpy(elf.bytes.data() + 0x8000, tags.data(), size);
    elf.segment(2, 0, 0x8000, size, size);
    return elf;
}

// Use the same CRT shape as scoped_entry.cpp but leave the native import
// resolution, loader checks and provider traps to the real command line.
Elf app(uint32_t iterations, std::string_view mode) {
    constexpr uint64_t entry = 0x1100, init = 0x1200;
    Elf elf(0xfe10);
    elf.put(24, entry);
    const bool search_guards = mode == "search-guards";
    const bool search_proof = mode == "search-proof", search_effects = mode == "search-effects";
    const auto rx = scalar_mode(mode) ? 8192 : 4096; // checked RET requires executable lookahead
    elf.segment(1, 5, 0x1000, rx, rx);
    const auto data_size = search_proof || search_effects ? 8192 : 4096;
    elf.segment(1, 6, 0x4000, data_size, data_size);
    elf.segment(1, 4, 0x7000, 0x4000, 0x4000);

    uint32_t name = 1;
    auto text = [&](std::string s) {
        const auto offset = name;
        std::memcpy(elf.bytes.data() + 0x7000 + name, s.c_str(), s.size() + 1);
        name += s.size() + 1;
        return offset;
    };
    // Each undefined function has a lazy JUMP_SLOT and RIP-relative PLT stub.
    auto bind = [&](uint64_t index, std::string symbol) {
        const auto sym = 0x7400 + index * 24;
        elf.put(sym, text(symbol));
        elf.bytes[sym + 4] = 0x12;
        const auto slot = 0x4000 + (index - 1) * 8;
        const auto rela = 0x9000 + (index - 1) * 24;
        elf.put(rela, slot);
        elf.put(rela + 8, (index << 32) | 7);
        const auto stub = 0x1300 + (index - 1) * 16;
        elf.put(stub, uint16_t{0x25ff});
        elf.put(stub + 2, int32_t(slot - stub - 6));
        return stub;
    };
    auto import = [&](uint64_t index, std::string nid, bool kernel = false) {
        return bind(index, nid + (kernel ? "#C#B" : "#D#A"));
    };
    // Vary both relocation order and the CRT call site for the session test.
    const bool indirect = mode == "indirect";
    const auto env = import(indirect ? 2 : 1, "bzQExy189ZI");
    const auto on_exit = import(indirect ? 1 : 2, "8G2LB+A3rzg");
    const auto missing = import(3, "BBBBBBBBBBB");
    const auto create = import(4, "6UgtwV+0zb4", true);
    const bool plugins = mode == "plugin" || mode == "plugin-bundled" || lookup_mode(mode);
    const auto load = plugins ? import(5, "wzvqT4UqKX8", true) : 0;
    const auto symbol = plugins ? import(6, "LwG8g3niqwA", true) : 0;
    const auto stop = plugins ? import(7, "QKd0qM58Qes", true) : 0;
    const bool archive = mode == "archive";
    const bool heap = mode == "heap-dependency";
    const bool reopen = mode == "reopen-dependency";
    const bool dependencies = mode == "dependencies" || heap || reopen;
    const bool tls = mode == "tls" || dependencies;
    const bool address_wait = mode == "address-wait";
    const bool recycle = mode == "recycle" || mode == "tls" || address_wait;
    const auto join = recycle ? import(5, "onNY9Byn-W8", true) : 0;
    const auto access = dependencies ? bind(5, "AccessOuter#E#C") : 0;
    const auto tls_get_addr = tls ? import(6, "vNe1w4diLCs", true) : 0;
    const bool clock = mode == "clock" || mode == "timeout";
    const auto tsc = clock ? import(5, "-2IRUCO--PM", true) : 0;
    const auto sleep = clock ? import(6, "1jfXLRVzisc", true) : 0;
    const bool reject = mode == "graphics-reject";
    const bool split = mode == "graphics-split";
    const bool pixels = mode == "graphics-pixels";
    const bool graphics = pixels || mode == "graphics" || reject || split;
    const bool multi = mode == "agc-multi", agc_session = graphics || multi;
    const auto allocate = agc_session ? import(5, "B+vc2AO2Zrc", true) : 0;
    const auto reserve = agc_session ? import(6, "7oxv3PPCumo", true) : 0;
    const auto map = agc_session ? import(7, "L-Q3LEjIbgA", true) : 0;
    const auto agc_init = agc_session ? bind(8, "23LRUSvYu1M#E#C") : 0;
    const auto shader = graphics ? bind(9, "f3dg2CSgRKY#E#C") : 0;
    const auto submit = graphics ? bind(10, "UglJIZjGssM#F#D") : 0;
    const bool continuation = pixels || reject || split || (graphics && iterations == 2);
    const auto finish = continuation ? import(11, "onNY9Byn-W8", true) : 0;
    const bool core = mode == "core";
    const bool once_targets = mode == "once-targets";
    const auto once = core || once_targets ? import(5, "DiGVep5yB5w") : 0;
    const auto exception = core ? import(6, "cfAXurvfl5o") : 0;
    const auto retain = core ? import(7, "PsrRUg671K0") : 0;
    const auto drop = core ? import(8, "MQFPAqQPt1s") : 0;
    const auto fill = core ? import(9, "h8GwqPFbu6I") : 0;
    const auto time = core ? import(10, "QBi7HCK03hw", true) : 0;
    const auto read = core ? bind(11, "AqBioC2vF3I#E#B") : 0;
    const auto xtime = core ? import(12, "jfRI3snge3o") : 0;
    const auto divide = core ? import(13, "802pFCwC9w0") : 0;
    const bool platform = mode == "platform", offline = mode == "offline", dialogs = mode == "dialogs";
    const bool network = mode == "net-plugin", pathless = mode == "pathless-offline";
    auto slots = core ? 13u : continuation ? 11u : graphics ? 10u : plugins ? 7u :
                 archive || clock || tls ? 6u : recycle || once_targets ? 5u : 4u;
    const auto protect = split ? import(++slots, "vSMAm3cxYTY", true) : 0;
    std::array<uint64_t, 6> auxiliary{};
    if (multi) {
        slots = 8;
        auxiliary = {bind(++slots, "6nths4DHNrs#E#C"), bind(++slots, "AAeX-U5-P3M#E#C"),
                     bind(++slots, "vieBRwlh1Lw#E#C"), bind(++slots, "6UzEidRZwkg#F#D"),
                     bind(++slots, "+T8Xo6LtFJI#F#D"), bind(++slots, "HF3YllT3mXU#F#D")};
    }
    const auto cosine = scalar_mode(mode) ? import(++slots, "-P6FNMzk2Kc") : 0;
    const auto fatal = mode == "lookup-required" ? import(++slots, "L1SBTkC+Cvw") : 0;
    std::array<uint64_t, 4> libc_threads{};
    if (libc_mode(mode)) {
        libc_threads = {import(++slots, "L7f7zYwBvZA"), import(++slots, "-QgqOT5u2Vk"),
                        import(++slots, "W0j6vCxh9Pc"), import(++slots, "onNY9Byn-W8", true)};
    }
    const auto open_file = archive ? import(5, "1G3lF1Gg1k8", true) : 0;
    const auto pread_file = archive ? import(6, "+r3rMFwItV4", true) : 0;
    elf.put(0x7800, 1u);
    const auto libc = text("libc");
    const auto kernel = text("libkernel");
    std::vector<uint64_t> tags{
        1, text("libc.prx"), 0x61000045, (257ull << 32) + libc, 0x61000049, (0x30001ull << 32) + libc,
        1, text("libkernel.prx"), 0x61000045, (0x10101ull << 32) + kernel, 0x61000049, (0x20001ull << 32) + kernel,
    };
    constexpr uint64_t tls_index = 0x4300;
    uint64_t system_name{}, report{}, remote_init{}, status{}, terminate{}, plugin_load{}, plugin_stop{};
    uint64_t video_open{}, pending{}, supported{}, close{}, keyboard{};
    uint64_t audio_init{}, audio_open{}, audio_state{}, audio_close{};
    auto modules = [&](std::initializer_list<std::string> names) {
        uint64_t module = 2;
        for (const auto& library : names) {
            const auto id = text(library);
            const uint64_t version = library == "libSceSsl" ? 0x201 : 0x101;
            tags.insert(tags.end(), {1, text(library + ".prx"), 0x61000045, (module << 48) + (version << 32) + id,
                                     0x61000049, ((module + 2) << 48) + (1ull << 32) + id});
            ++module;
        }
    };
    if (platform) {
        modules({"libSceSystemService", "libSceRemoteplay", "libSceVideoOut", "libSceIme", "libSceAudioOut"});
        system_name = bind(++slots, "SsC-m-S9JTA#E#C");
        report = bind(++slots, "3s8cHiCBKBE#E#C");
        remote_init = bind(++slots, "k1SwgkMSOM8#F#D");
        status = bind(++slots, "g3PNjYKWqnQ#F#D");
        terminate = bind(++slots, "BOwybKVa3Do#F#D");
        video_open = bind(++slots, "Up36PTk687E#G#E");
        pending = bind(++slots, "zgXifHT9ErY#G#E");
        supported = bind(++slots, "Nv8c-Kb+DUM#G#E");
        close = bind(++slots, "uquVH4-Du78#G#E");
        keyboard = bind(++slots, "dKadqZFgKKQ#H#F");
        audio_init = bind(++slots, "JfEPXVxhFqA#I#G");
        audio_open = bind(++slots, "ekNvsT22rsY#I#G");
        audio_state = bind(++slots, "GrQ9s4IrNaQ#I#G");
        audio_close = bind(++slots, "s1--uE9mBFw#I#G");
        plugin_load = import(++slots, "wzvqT4UqKX8", true);
        plugin_stop = import(++slots, "QKd0qM58Qes", true);
    }
    constexpr std::array network_imports{
        "dgJBaeJnGpo#E#C", "K7RlrTkI-mw#E#C", "rMyh97BU5pY#E#C",
        "hdpVEUDFW3s#F#D", "0K1yQ6Lv-Yc#F#D", "TDfQqO-gMbY#F#D",
        "3JCe3lCbQ8A#G#E", "YiBUtz-pGkc#G#E", "+wCt7fCijgk#G#E", "mmyOCxQMVYQ#G#E",
        "rbqZig38AT8#G#E", "IZ-qjhRqvjk#G#E", "9XYJwCf3lEA#G#E", "c8D9qIjo8EY#G#E",
        "e-ZuhGEoeC4#H#F", "g8cM39EUZ6o#I#G", "eR2bZFAAU0Q#I#G",
        "amuBfI-AQc4#J#H", "SUEVes8gvmw#J#H", "3hBvwqEwqj8#J#H"
    };
    std::array<uint64_t, network_imports.size()> net{};
    if (offline) {
        modules({"libSceNet", "libSceSsl", "libSceHttp2", "libSceNpManager", "libSceSysmodule", "libSceRudp"});
        for (size_t i = 0; i < net.size(); ++i) net[i] = bind(++slots, network_imports[i]);
    }
    constexpr std::array pathless_imports{
        "dgJBaeJnGpo#E#C", "K7RlrTkI-mw#E#C", "hdpVEUDFW3s#F#D", "0K1yQ6Lv-Yc#F#D",
        "A9cVMUtEp4Y#G#E", "Ik-KpLTlf7Q#G#E", "0gYjPTR-6cY#G#E", "qgxDBjorUxs#G#E", "Aeu5wVKkF9w#G#E",
        "1e2BNwI-XzE#G#E", "0a2TBNfE3BU#G#E", "yuO2H2Uvnos#G#E", "aCYPMSUIaP8#G#E", "P5pdoykPYTk#G#E",
        "ysmw6J-P8Ak#H#F", "GtuZGmN-tKw#H#F", "r8mVMwlafF8#H#F", "Z9Q9LzQDXf0#H#F", "CqJuNXo5yiM#H#F",
        "g8cM39EUZ6o#I#G", "eR2bZFAAU0Q#I#G"
    };
    std::array<uint64_t, pathless_imports.size()> pathless_calls{};
    if (pathless) {
        modules({"libSceNet", "libSceSsl", "libSceHttp", "libSceNpSessionSignaling", "libSceSysmodule"});
        for (size_t i = 0; i < pathless_calls.size(); ++i) pathless_calls[i] = bind(++slots, pathless_imports[i]);
    }
    constexpr std::array dialog_imports{
        "g8cM39EUZ6o#E#C", "eR2bZFAAU0Q#E#C", "sTFqbfXJGG4#F#D", "loE6cNuCUtk#F#D",
        "KHfpjj9Pucg#F#D", "-umGRHNUiZU#F#D", "ZeYpKhsLfG0#F#D", "zdgiIPRqET4#F#D",
        "s9e3+YpRnzw#G#E", "4tPhsP6FpDI#G#E", "ERKzksauAJA#G#E", "hay1CfTmLyA#G#E",
        "fH46Lag88XY#G#E", "yEiJ-qqr6Cg#G#E", "YuH2FA7azqQ#G#E"
    };
    std::array<uint64_t, dialog_imports.size()> dialog{};
    if (dialogs) {
        modules({"libSceSysmodule", "libSceVrSetupDialog"});
        tags.insert(tags.end(), {1, text("libSceSaveDataDialog.native.prx"),
            0x61000045, (0x40101ull << 32) + text("libSceSaveDataDialog"),
            0x61000049, (0x60001ull << 32) + text("libSceSaveDataDialog.native")});
        for (size_t i = 0; i < dialog.size(); ++i) dialog[i] = bind(++slots, dialog_imports[i]);
        plugin_load = import(++slots, "wzvqT4UqKX8", true);
        plugin_stop = import(++slots, "QKd0qM58Qes", true);
    }
    constexpr std::array ctl_imports{
        "UJ+Z7Q+4ck0#E#C", "iQw3iQPhvUQ#E#C", "JO4yuTuMoKI#E#C", "Z4wwCFiBELQ#E#C", "Rqm2OnZMCz0#E#C"};
    std::array<uint64_t, ctl_imports.size()> ctl{};
    if (network) {
        modules({"libSceNetCtl"});
        for (size_t i = 0; i < ctl.size(); ++i) ctl[i] = bind(++slots, ctl_imports[i]);
        plugin_load = import(++slots, "wzvqT4UqKX8", true);
        plugin_stop = import(++slots, "QKd0qM58Qes", true);
    }
    const auto umtx = address_wait ? import(++slots, "04AjkP0jO9U", true) : 0;
    const auto resolve = reopen ? import(++slots, "LwG8g3niqwA", true) : 0;
    if (reopen) {
        plugin_load = import(++slots, "wzvqT4UqKX8", true);
        plugin_stop = import(++slots, "QKd0qM58Qes", true);
    }
    const bool proof = mode == "sort-proof";
    const bool dispatch = mode == "sort-hit" || mode == "sort-miss" || mode == "sort-mixed";
    const bool sort = dispatch || proof || mode == "sort-native" || mode == "sort-effects";
    const auto qsort = sort ? import(++slots, "AEJdIVZTEmo") : 0;
    const auto kernel_clock = mode == "kernel-clock" ? import(++slots, "lLMT9vJAck0", true) : 0;
    const auto tail = mode == "search-tail" ? import(++slots, "Ovb2dSJOAuE") : 0;
    const auto bsearch = mode == "search" || search_proof || search_effects || search_guards || tail ? import(++slots, "NesIgTmfF0Q") : 0;
    elf.put(0x7804, slots + 1);
    if (core) tags.insert(tags.end(), {0x61000049, (0x40001ull << 32) + text("libScePosix")});
    if (dependencies) {
        const auto outer = text("outer");
        tags.insert(tags.end(), {1, text("outer.prx"), 0x61000045, (0x20101ull << 32) + outer,
                                  0x61000049, (0x40001ull << 32) + outer});
    }
    if (tls) {
        elf.segment(7, 4, 0x4400, 16, 24);
        elf.put(0x4408, 42ull);
        elf.put(0x4410, 99ull); // outside the template, never copied into tbss
        elf.put(tls_index + 8, 8ull);
        elf.put(0x8800, tls_index);
        elf.put(0x8808, 16ull); // R_X86_64_DTPMOD64 supplies the module ID
        uint64_t next = 0x8800 + 24;
        if (heap) {
            // A process replacement table. The initializer publishes the
            // address of its call count, malloc returns that address.
            constexpr uint64_t params = 0x4600, lib = 0x4700, api = 0x4800, ops = 0x4900;
            elf.segment(0x61000001, 4, params, 0x60, 0x60);
            elf.put(params, 0x60ull);
            elf.put(params + 8, 0x54942524full);
            elf.put(lib, 0xa0ull);
            elf.put(lib + 8, 0x10000000dull);
            elf.put(api, 0x78ull);
            elf.put(api + 8, 2ull);
            elf.put(ops, 0xc0ull);
            elf.put(ops + 8, 3ull);
            auto pointer = [&](uint64_t slot, uint64_t target) {
                elf.put(next, std::array<uint64_t, 3>{slot, 8, target});
                next += 24;
            };
            pointer(params + 0x38, lib);
            pointer(lib + 0x30, api);
            pointer(lib + 0x38, ops);
            for (unsigned i = 0; i < 12; ++i) {
                pointer(api + 16 + 8 * i, i == 0 ? 0x1500 : i == 2 ? 0x1520 : init);
                pointer(ops + 16 + 8 * i, init);
            }
        }
        tags.insert(tags.end(), {7, 0x8800, 8, next - 0x8800, 9, 24});
    }
    if (agc_session) {
        const auto agc = text("libSceAgc"), driver = text("libSceAgcDriver");
        tags.insert(tags.end(), {
            1, text("libSceAgc.prx"), 0x61000045, (0x20101ull << 32) + agc, 0x61000049, (0x40001ull << 32) + agc,
            1, text("libSceAgcDriver.prx"), 0x61000045, (0x30101ull << 32) + driver, 0x61000049, (0x50001ull << 32) + driver});
    }
    tags.insert(tags.end(), {
        12, init, 5, 0x7000, 10, name, 6, 0x7400, 11, 24, 4, 0x7800,
        23, 0x9000, 2, slots * 24, 20, 7, 0, 0});
    const auto size = tags.size() * sizeof(uint64_t);
    std::memcpy(elf.bytes.data() + 0x8000, tags.data(), size);
    elf.segment(2, 0, 0x8000, size, size);

    auto pc = entry;
    auto emit = [&](std::initializer_list<uint8_t> code) {
        std::copy(code.begin(), code.end(), elf.bytes.begin() + pc);
        pc += code.size();
    };
    auto displacement = [&](uint64_t target) {
        elf.put(pc, int32_t(target) - int32_t(pc + 4));
        pc += 4;
    };
    auto call = [&](uint64_t target) { emit({0xe8}); displacement(target); };
    emit({0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x50,
          0x44, 0x8b, 0x37, 0x48, 0x89, 0xf3, 0x4c, 0x8d, 0x7f, 8});
    if (indirect) {
        emit({0xff, 0x15});
        displacement(0x4008);
    } else call(env);
    emit({0x48, 0x89, 0xdf});
    call(on_exit);
    emit({0x48, 0x8d, 0x3d});
    displacement(init);
    call(on_exit);
    call(init);
    elf.bytes[init] = 0xc3;

    if (cosine) {
        // Keep the instruction stream and call site identical. Alternate
        // cosf(+0) and cosf(+inf) in the mixed control. Check every result,
        // untouched EAX and sticky guest errno before the terminal marker.
        const bool mixed = mode == "scalar-mixed", refused = mode == "scalar-refused";
        auto imm = [&](uint32_t x) { elf.put(pc, x); pc += 4; };
        constexpr uint32_t infinity = 0x7f800000, one = 0x3f800000, indefinite = 0xffc00000;
        emit({0xb8}); imm(91); // eax
        emit({0xb9}); imm(refused ? infinity : 0); // ecx
        emit({0xba}); imm(refused ? indefinite : one); // edx
        emit({0xbe}); imm(iterations); // esi
        emit({0xbb}); imm(0x61003000); // scoped main errno
        emit({0xc7,0x03}); imm(17);
        const auto loop = pc;
        emit({0xc5,0xf9,0x6e,0xc1}); // vmovd xmm0,ecx
        call(cosine);
        emit({0xc5,0xf9,0x7e,0xc7, 0x39,0xd7, 0x74,1,0xcc}); // vmovd edi,xmm0; cmp edi,edx
        emit({0x83,0xf8,91, 0x74,1,0xcc});
        emit({0x81,0xf1}); imm(mixed ? infinity : 0);
        emit({0x81,0xf2}); imm(mixed ? indefinite ^ one : 0);
        emit({0xff,0xce, 0x0f,0x85}); displacement(loop);
        emit({0x83,0x3b,uint8_t(refused || (mixed && iterations > 1) ? 33 : 17), 0x74,1,0xcc});
        call(missing);
        emit({0xc3});
        return elf;
    }

    auto plugin_args = [&](uint64_t log, uint64_t result) {
        emit({0xbe,4,0,0,0, 0x48,0x8d,0x15}); displacement(log); // size and args
        emit({0x31,0xc9, 0x45,0x31,0xc0, 0x4c,0x8d,0x0d}); displacement(result);
    };
    // Trap before the final marker on any incorrect service return.
    auto expect = [&](uint64_t target, uint32_t result) {
        call(target);
        emit({0x3d}); elf.put(pc, result); pc += 4; // cmp eax,imm32
        emit({0x74,1,0xcc});
    };
    if (platform || offline || dialogs || network || pathless || libc_mode(mode)) {
        emit({0xe9}); displacement(0x1500);
        pc = 0x1500;
    }
    if (libc_mode(mode)) {
        const auto& [detach, assertion, cpp_error, wait] = libc_threads;
        constexpr uint64_t handle = 0x4200, sentinel = 0x4208, result = 0x4210, child = 0x1900;
        elf.put(sentinel, 85ull);
        auto start = [&] {
            emit({0x48,0x8d,0x3d}); displacement(handle);
            emit({0x31,0xf6, 0x48,0x8d,0x15}); displacement(child);
            emit({0xb9,42,0,0,0, 0x45,0x31,0xc0}); // worker argument and null name
            expect(create, 0);
        };
        auto target = [&] { emit({0x48,0x8b,0x3d}); displacement(handle); };
        auto consume = [&](uint64_t out, uint32_t status) {
            target();
            emit({0x48,0x8d,0x35}); displacement(out);
            expect(wait, status);
        };
        start();
        target(); expect(detach, 0);
        target(); expect(detach, 4); // already detached
        consume(sentinel, 0x80020016);
        emit({0x31,0xff}); expect(detach, 4);
        emit({0xbf,1,0,0,0}); expect(detach, 4);
        start();
        consume(result, 0); // a different worker remains joinable
        target(); expect(detach, 4); // consumed join
        emit({0x89,0xc2, 0x48,0x8b,0x3d}); displacement(sentinel);
        emit({0x48,0x8b,0x35}); displacement(result);
        if (mode == "libc-detach") call(missing);
        else {
            emit({0xe9}); displacement(0x1800);
            pc = 0x1800;
            emit({0xbf,0xfe,0xff,0xff,0xff}); // signed error -2, unusable assertion string
            call(mode == "libc-assert" ? assertion : cpp_error);
        }
        emit({0xcc}); // a terminal handler must never return
        pc = child;
        emit({0x48,0x89,0xf8,0xc3}); // return the argument
        return elf;
    }
    if (network) {
        const auto& [add, poll, nat, term, remove] = ctl;
        constexpr uint64_t log = 0x4100, path = 0x4200, info = 0x4300, events = 0x4320, callback = 0x1a00;
        constexpr char file[] = "/app0/Media/Plugins/guest.prx";
        std::memcpy(elf.bytes.data()+path, file, sizeof(file));
        elf.put(info, 16u);
        elf.put(info+4, 42u);
        auto arg = [&](uint64_t a) { emit({0x48,0x8d,0x3d}); displacement(a); };
        auto subscribe = [&](uint8_t id) {
            arg(callback);
            emit({0x48,0xbe, id,0,0,0,1,0,0,0}); // opaque pointer above 4 GiB
            emit({0x48,0x8d,0x15}); displacement(events+4);
            expect(add, 0);
        };
        arg(path); plugin_args(log, log+4); expect(plugin_load, 1);
        // No online service is needed to initialize. Ask for NAT only afterwards.
        arg(info); expect(nat, 0x80412108);
        subscribe(3); subscribe(5);
        expect(poll, 0); expect(poll, 0);
        subscribe(7); call(term);
        expect(poll, 0);
        emit({0x31,0xff}); expect(remove, 0x80412104);
        emit({0xbf,1,0,0,0}); plugin_args(log, log+4); expect(plugin_stop, 0);
        emit({0x8b,0x3d}); displacement(log);
        emit({0x8b,0x35}); displacement(events);
        emit({0x8b,0x15}); displacement(info+4);
        call(missing);
        pc = callback;
        emit({0x83,0xff,1, 0x74,1,0xcc}); // disconnected
        emit({0x48,0x89,0xf0, 0x48,0xc1,0xe8,32, 0x83,0xf8,1, 0x74,1,0xcc});
        emit({0x6b,0x05}); elf.put(pc, int32_t(events-pc-5)); pc += 4;
        emit({10, 0x01,0xf0, 0x89,0x05}); displacement(events); // append low digit
        emit({0xc3});
        return elf;
    }
    if (dialogs) {
        const auto& [start, stop, init, open, poll, result, close, term,
                     save_init, show, status, progress, cancel, get, done] = dialog;
        const auto id = [&](uint32_t n) { emit({0xbf}); elf.put(pc, n); pc += 4; };
        const auto arg = [&](uint64_t a) { emit({0x48,0x8d,0x3d}); displacement(a); };
        constexpr uint64_t vr = 0x4100, out = 0x4140, log = 0x4160, path = 0x4200;
        constexpr uint64_t params = 0x4300, saved = 0x4400;
        constexpr char file[] = "/app0/Media/Plugins/guest.prx";
        std::memcpy(elf.bytes.data()+path, file, sizeof(file));
        elf.put(vr, 56ull);
        elf.put(out, UINT32_MAX);
        elf.put(params+52, 5u); // progress dialog with an opaque caller token
        elf.put(params+112, 42ull);
        id(0x130); expect(start, 0);
        expect(init, 0);
        arg(vr); expect(open, 0);
        expect(poll, 3);
        arg(path); plugin_args(log, log+4); expect(plugin_load, 1);
        id(1); plugin_args(log, log+4); expect(plugin_stop, 0);
        arg(out); expect(result, 0);
        expect(close, 0);
        expect(term, 0);
        id(0x130); expect(stop, 0);
        id(0xa0); expect(start, 0);
        expect(save_init, 0);
        arg(params); expect(show, 0);
        expect(status, 2);
        id(0); emit({0xbe,50,0,0,0}); expect(progress, 0);
        expect(cancel, 0);
        expect(status, 3);
        arg(saved); expect(get, 0);
        expect(done, 0);
        id(0xa0); expect(stop, 0);
        emit({0x8b,0x3d}); displacement(out);
        emit({0x8b,0x35}); displacement(log);
        emit({0x8b,0x15}); displacement(saved+4);
        emit({0x8b,0x0d}); displacement(saved+32);
        call(missing);
        return elf;
    }
    if (pathless) {
        const auto& [pool, drop_pool, ssl, drop_ssl, http, term, tmpl, connect, request, send,
                     response, length, headers, receive, initialize, context, prepare, destroy,
                     end, load_module, unload_module] = pathless_calls;
        constexpr uint64_t code = 0x4100, bytes = 0x4108, header = 0x4110, count = 0x4118, data = 0x4120;
        constexpr uint64_t handle = 0x4128, agent = 0x4140, url = 0x4160, config = 0x4200, user = 0x4240;
        elf.put(code, 85u);
        elf.put(bytes, 42ull);
        elf.put(header, 65ull);
        elf.put(count, 99ull);
        elf.put(data, 123ull);
        constexpr char address[] = "https://example.invalid/";
        std::memcpy(elf.bytes.data() + agent, "fixture", 8);
        std::memcpy(elf.bytes.data() + url, address, sizeof(address));
        elf.put(config + 8, 65536ull);
        elf.put(user, 7u);
        auto id = [&](uint32_t value) { emit({0xbf}); elf.put(pc, value); pc += 4; };
        auto arg = [&](uint64_t at) { emit({0x48,0x8d,0x3d}); displacement(at); };
        auto out = [&](uint64_t at) { emit({0x48,0x8d,0x35}); displacement(at); };
        auto third = [&](uint64_t at) { emit({0x48,0x8d,0x15}); displacement(at); };
        arg(agent); emit({0xbe,0,0x20,0,0}); expect(pool, 1);
        id(65536); expect(ssl, 1);
        id(1); emit({0xbe,1,0,0,0, 0xba,0,0,1,0}); expect(http, 1);
        id(1); out(agent); emit({0xba,2,0,0,0, 0x31,0xc9}); expect(tmpl, 2);
        id(2); out(url); emit({0x31,0xd2}); expect(connect, 3);
        id(3); emit({0x31,0xf6}); third(url); emit({0x31,0xc9}); expect(request, 4);
        // Only the offline send result selects the local fallback. All
        // unavailable response queries must preserve the caller's buffers.
        constexpr uint32_t disconnected = 0x80431063;
        id(4); emit({0x31,0xf6, 0x31,0xd2}); expect(send, disconnected);
        id(4); out(code); expect(response, disconnected);
        id(4); out(code); third(bytes); expect(length, disconnected);
        id(4); out(header); third(count); expect(headers, disconnected);
        id(4); out(data); emit({0xba,8,0,0,0}); expect(receive, disconnected);
        id(1); expect(term, 0);
        id(1); expect(drop_ssl, 0);
        id(1); expect(drop_pool, 0);
        id(0x112); expect(load_module, 0);
        arg(config); expect(initialize, 0);
        arg(user); out(handle); expect(context, 0);
        emit({0x8b,0x3d}); displacement(handle);
        out(code); expect(prepare, 0x80552d06);
        emit({0x8b,0x3d}); displacement(handle);
        expect(destroy, 0);
        expect(end, 0);
        id(0x112); expect(unload_module, 0);
        emit({0x8b,0x3d}); displacement(code);
        emit({0x48,0x8b,0x35}); displacement(bytes);
        emit({0x48,0x8b,0x15}); displacement(header);
        emit({0x48,0x8b,0x0d}); displacement(count);
        emit({0x4c,0x8b,0x05}); displacement(data);
        emit({0x44,0x8b,0x0d}); displacement(handle);
        call(missing);
        return elf;
    }
    if (offline) {
        const auto& [pool, drop_pool, stats, ssl, drop_ssl, authorities, http, term, tmpl, request, send,
                     cancel, response, remove, reachable, load_module, unload_module, rudp, handler, end] = net;
        constexpr uint64_t sizes = 0x4100, certs = 0x4120, code = 0x4140, reach = 0x4150;
        for (auto at : {sizes, certs, code, reach}) elf.put(at, UINT32_MAX);
        constexpr char url[] = "https://example.invalid/";
        std::memcpy(elf.bytes.data()+0x4170, "GET", 4);
        std::memcpy(elf.bytes.data()+0x4180, url, sizeof(url));
        auto id = [&](uint8_t value) { emit({0xbf,value,0,0,0}); }; // mov edi,value
        auto out = [&](uint64_t at) { emit({0x48,0x8d,0x35}); displacement(at); };
        id(0); emit({0xbe,0,0x20,0,0}); expect(pool, 1);
        id(1); out(sizes); expect(stats, 0);
        emit({0xbf,0,0,1,0}); expect(ssl, 1);
        id(1); out(certs); expect(authorities, 0x8095f004);
        id(1); emit({0xbe,1,0,0,0, 0xba,0,0,1,0, 0xb9,4,0,0,0}); expect(http, 1);
        id(1); emit({0x31,0xf6, 0xba,3,0,0,0, 0x31,0xc9}); expect(tmpl, 2);
        auto open_request = [&](uint32_t handle) {
            id(2); out(0x4170);
            emit({0x48,0x8d,0x15}); displacement(0x4180);
            emit({0x31,0xc9}); expect(request, handle);
        };
        auto transmit = [&](uint8_t handle, uint32_t result) {
            id(handle); emit({0x31,0xf6, 0x31,0xd2}); expect(send, result);
        };
        open_request(3);
        transmit(3, 0x80431063); // disconnected, no HTTP response
        id(3); out(code); expect(response, 0);
        open_request(4);
        id(4); expect(cancel, 0);
        transmit(4, 0x817b1080);
        id(4); expect(remove, 0);
        id(1); expect(term, 0);
        transmit(3, 0x817b1100); // the context retired its remaining request
        id(1); expect(drop_ssl, 0);
        id(1); expect(drop_pool, 0);
        id(1); out(reach); expect(reachable, 0);
        id(0x21); expect(load_module, 0);
        emit({0x48,0x8d,0x3d}); displacement(0x4300);
        emit({0xbe,0x58,0x0c,0,0}); expect(rudp, 0);
        expect(rudp, 0x80770002);
        id(0); expect(handler, 0x80770022);
        expect(end, 0);
        expect(end, 0x80770001);
        id(0x21); expect(unload_module, 0);
        emit({0x8b,0x3d}); displacement(sizes);
        emit({0x8b,0x35}); displacement(certs);
        emit({0x8b,0x15}); displacement(code);
        emit({0x8b,0x0d}); displacement(reach);
        call(missing);
        return elf;
    }
    if (platform) {
        constexpr uint64_t name_at = 0x4100, status_at = 0x4150;
        elf.put(status_at, UINT32_MAX);
        emit({0xbf,6,0,0,0, 0x48,0x8d,0x35}); displacement(name_at);
        emit({0xba,65,0,0,0});
        expect(system_name, 0);
        emit({0x31,0xff});
        expect(report, 0);
        expect(keyboard, 0x80bc0002); // no open keyboard
        expect(status, 0x80fc0004);
        emit({0x31,0xff, 0x31,0xf6});
        expect(remote_init, 0);
        expect(remote_init, 0x80fc0003);
        emit({0x48,0x8d,0x35}); displacement(status_at);
        expect(status, 0);
        // The plugin queries Remote Play during its initializer. The query
        // overwrites the sentinel, then the initializer and finalizer append 1 and 3.
        constexpr uint64_t log = 0x4160, path = 0x4200;
        constexpr char file[] = "/app0/Media/Plugins/guest.prx";
        std::memcpy(elf.bytes.data() + path, file, sizeof(file));
        elf.put(log, 77u);
        emit({0x48,0x8d,0x3d}); displacement(path);
        plugin_args(log, log + 4);
        expect(plugin_load, 1);
        emit({0xbf,1,0,0,0});
        plugin_args(log, log + 4);
        expect(plugin_stop, 0);
        expect(terminate, 0);
        expect(status, 0x80fc0004);
        emit({0xbf,255,0,0,0, 0x31,0xf6, 0x31,0xd2, 0x31,0xc9});
        expect(video_open, 1);
        emit({0xbf,1,0,0,0, 0xbe,1,0,0,0, 0x31,0xd2, 0x31,0xc9, 0x45,0x31,0xc0});
        expect(supported, 1);
        emit({0xbf,1,0,0,0});
        expect(pending, 0);
        expect(close, 0);
        expect(pending, 0x8029000b);
        // Open the muted main port with 256 stereo frames at 48 kHz.
        constexpr uint64_t port = 0x4180;
        expect(audio_init, 0);
        emit({0xbf,255,0,0,0, 0x31,0xf6, 0x31,0xd2, 0xb9,0,1,0,0,
              0x41,0xb8,0x80,0xbb,0,0, 0x41,0xb9,1,0,0,0});
        expect(audio_open, 1);
        emit({0xbf,1,0,0,0, 0x48,0x8d,0x35}); displacement(port);
        expect(audio_state, 0);
        expect(audio_close, 0);
        emit({0x8b,0x3d}); displacement(name_at);
        emit({0x8b,0x35}); displacement(status_at);
        emit({0x8b,0x15}); displacement(log);
        emit({0x8b,0x0d}); displacement(port);
        call(missing);
        return elf;
    }

    if (kernel_clock) {
        constexpr uint64_t result = 0x4100;
        elf.put(result + 8, UINT64_MAX);
        for (uint8_t id : {15, 3}) {
            emit({0xbf,id,0,0,0, 0x48,0x8d,0x35}); displacement(result);
            call(kernel_clock);
        }
        emit({0x89,0xc7, 0x48,0x8b,0x35}); displacement(result + 8); // errno return and nanoseconds
        call(missing);
        emit({0xc3});
        return elf;
    }
    if (search_guards) {
        // Exact proof, but aliasing, short stride and an unbacked final
        // record must all decline. Only the middle record is ever touched.
        constexpr uint64_t key = 0x4120, compare = 0x1800;
        elf.put(key, 5u);
        elf.put(0x4ffc, 5u);
        auto probe = [&](uint64_t k, uint64_t base, uint8_t n, uint8_t stride) {
            emit({0x48,0x8d,0x3d}); displacement(k);
            emit({0x48,0x8d,0x35}); displacement(base);
            emit({0xba,n,0,0,0, 0xb9,stride,0,0,0, 0x4c,0x8d,0x05}); displacement(compare);
            call(bsearch);
            if (n) emit({0x48,0x39,0xf0}); // RAX == final RSI
            else emit({0x48,0x85,0xc0});
            emit({0x74,1,0xcc});
        };
        probe(key, key, 0, 4);
        probe(key, key, 1, 4);
        probe(key, 0x4ffc, 1, 2);
        probe(key, 0x4ff8, 3, 4);
        call(missing);
        emit({0xc3});
        pc = compare;
        emit({0x8b,0x07,0x3b,0x06,0x0f,0x97,0xc0,0x1c,0,0x0f,0xbe,0xc0,0xc3});
        return elf;
    }
    if (search_proof || search_effects) {
        // Stride seven, with the middle dword split across two pages.
        constexpr uint64_t base = 0x5000 - 2 - 3 * 7, key = 0x4141, compare = 0x1800;
        constexpr uint64_t count = 0x4160, expected = 0x4180;
        unsigned index = 0;
        for (auto v : {1u,2u,5u,5u,5u,9u,UINT32_MAX}) {
            elf.put(base + index * 7, v);
            elf.put(base + index * 7 + 4, uint8_t(index + 1));
            ++index;
        }
        index = 0;
        for (auto i : {0, 3,1,0, 3,5,6, 3, 3,5,4}) elf.put(expected + 4 * index++, 7 * i);
        emit({0xe9}); displacement(0x1500);
        pc = 0x1500;
        emit({0x48,0x89,0xe3, 0x41,0xbc}); // save rsp, loop in r12d
        elf.put(pc, iterations); pc += 4;
        const auto repeat = pc;
        emit({0x31,0xc0, 0x89,0x05}); displacement(count);
        auto probe = [&](uint32_t value, uint8_t n, unsigned last, bool hit) {
            emit({0xb8}); elf.put(pc, value); pc += 4;
            emit({0x89,0x05}); displacement(key);
            emit({0x48,0x8d,0x3d}); displacement(key);
            emit({0x48,0x8d,0x35}); displacement(base);
            emit({0xba,n,0,0,0, 0xb9,7,0,0,0, 0x4c,0x8d,0x05}); displacement(compare);
            call(bsearch);
            emit({0x48,0x39,0xdc,0x74,1,0xcc}); // rsp
            emit({0x48,0x8d,0x15}); displacement(base + last * 7);
            emit({0x48,0x39,0xd6,0x74,1,0xcc}); // final rsi
            if (hit) emit({0x48,0x39,0xd0});
            else emit({0x48,0x85,0xc0});
            emit({0x74,1,0xcc});
            emit({0x48,0x39,0x7c,0x24,0xe0,0x74,1,0xcc}); // saved key
            emit({0x48,0x39,0x74,0x24,0xe8,0x74,1,0xcc}); // saved record
            emit({0x48,0x83,0x7c,0x24,0xf0,0,0x74,1,0xcc});
        };
        probe(1, 1, 0, true);
        probe(1, 7, 0, true);
        probe(UINT32_MAX, 7, 6, true);
        probe(5, 7, 3, true);
        probe(6, 7, 4, false);
        emit({0x8b,0x3d}); displacement(count);
        emit({0x41,0xff,0xcc,0x0f,0x85}); displacement(repeat);
        call(missing);
        emit({0xc3});
        pc = compare;
        if (search_effects) {
            // Check both guest pointers against an independent midpoint trace.
            emit({0x48,0x8d,0x15}); displacement(key);
            emit({0x48,0x39,0xd7,0x74,1,0xcc});
            emit({0x8b,0x05}); displacement(count);
            emit({0x48,0x8d,0x15}); displacement(expected);
            emit({0x8b,0x04,0x82,0x48,0x8d,0x15}); displacement(base);
            emit({0x48,0x01,0xd0,0x48,0x39,0xc6,0x74,1,0xcc});
            emit({0xff,0x05}); displacement(count);
        }
        emit({0x8b,0x07,0x3b,0x06,0x0f,0x97,0xc0,0x1c,0,0x0f,0xbe,0xc0,0xc3});
        return elf;
    }
    if (bsearch) {
        constexpr uint64_t values = 0x4100, key = 0x4120, compare = 0x1800;
        elf.put(values, std::array<uint32_t, 3>{1,2,3});
        if (tail) {
            // The low byte and following zero form a NUL-terminated string.
            // Jump into strcmp from the comparator, preserving its caller.
            emit({0x48,0x89,0xe3}); // mov rbx,rsp
            for (auto k : {3u,4u}) {
                elf.put(key+4*k, k);
                emit({0x48,0x8d,0x3d}); displacement(key+4*k);
                emit({0x48,0x8d,0x35}); displacement(values);
                emit({0xba,3,0,0,0, 0xb9,4,0,0,0, 0x4c,0x8d,0x05}); displacement(compare);
                call(bsearch);
                if (k==3) emit({0x49,0x89,0xc4}); // save exact hit in r12
            }
            emit({0x48,0x89,0xc6, 0x4c,0x89,0xe7, 0x48,0x8d,0x15}); displacement(values);
            emit({0x48,0x29,0xd7, 0x48,0x89,0xe2, 0x48,0x29,0xda}); // hit offset, miss, stack delta
            call(missing);
            emit({0xc3});
            pc = compare;
            emit({0xe9}); displacement(tail);
            return elf;
        }
        elf.put(key, 2u);
        for (uint8_t count : {0,3}) {
            emit({0x48,0x8d,0x3d}); displacement(key);
            emit({0x48,0x8d,0x35}); displacement(values);
            emit({0xba,count,0,0,0, 0xb9,4,0,0,0, 0x4c,0x8d,0x05}); displacement(compare);
            call(bsearch);
        }
        emit({0x8b,0x38}); // report the value found by the one comparison
        call(missing);
        emit({0xc3});
        pc = compare;
        emit({0x8b,0x07,0x2b,0x06,0xc3});
        return elf;
    }
    if (sort) {
        constexpr uint64_t values = 0x4100, sequence = 0x4120, count = 0x4124, compare = 0x1800;
        emit({0xe9}); displacement(0x1500);
        pc = 0x1500;
        emit({0x41,0xbc}); elf.put(pc, iterations); pc += 4;
        const auto repeat = pc;
        auto store = [&](uint64_t at, uint32_t value) {
            emit({0xb8}); elf.put(pc, value); pc += 4;
            emit({0x89,0x05}); displacement(at);
        };
        store(sequence, 0);
        store(count, 0);
        // Eight-byte records bypass the narrow four-byte service.
        const uint8_t width = proof ? 8 : 4;
        uint64_t at = values;
        for (auto v : {2,0,3,1}) {
            store(at, proof && v == 3 ? 2 : v); // Tie the two records with distinct payloads.
            if (proof) store(at + 4, 10 + v);
            at += width;
        }
        emit({0x48,0x8d,0x3d}); displacement(values);
        emit({0xbe,4,0,0,0, 0xba,width,0,0,0, 0x48,0x8d,0x0d}); displacement(compare);
        if (dispatch) {
            // The loop counter is positive. Give discovery an edge to the first
            // body only. Choose the live target at one site from writable data.
            elf.put(0x4128, unsigned(mode == "sort-mixed"));
            elf.put(0x412c, unsigned(mode == "sort-miss"));
            emit({0x45,0x85,0xe4, 0x0f,0x84}); displacement(compare);
            emit({0x44,0x89,0xe0, 0x23,0x05}); displacement(0x4128);
            emit({0x0b,0x05}); displacement(0x412c);
            emit({0xc1,0xe0,8, 0x48,0x01,0xc1}); // rcx += ((r12 & mask) | bias) << 8
        }
        call(qsort);
        for (uint8_t i = 0; i < 4; ++i) {
            emit({0x8b,0x05}); displacement(values + i * width);
            const uint8_t expected = proof && i == 3 ? 2 : i;
            emit({0x83,0xf8,expected, 0x74,1,0xcc});
            if (proof) {
                emit({0x8b,0x05}); displacement(values + i * width + 4);
                emit({0x83,0xf8,uint8_t(i+10), 0x74,1,0xcc});
            }
        }
        if (dispatch) {
            // Every iteration must append (2,0),(3,1),(0,1),(2,1),(2,3) exactly once.
            emit({0x81,0x3d}); displacement(sequence - 4);
            emit({0x9b,0xd1,0x08,0, 0x74,1,0xcc});
            emit({0x83,0x3d}); displacement(count - 1);
            emit({5, 0x74,1,0xcc});
        }
        emit({0x8b,0x3d}); displacement(sequence);
        emit({0x8b,0x35}); displacement(count);
        emit({0x41,0xff,0xcc, 0x0f,0x85}); displacement(repeat);
        call(missing);
        emit({0xc3}); // Keep the continuation out of padding and the callback body.
        for (unsigned i = 0; i < (dispatch ? 2u : 1u); ++i) {
            pc = compare + i * 256;
            if (dispatch || mode == "sort-effects") {
                // Append the two 2-bit keys to a guest word, then increment the call count.
                emit({0x8b,0x15}); displacement(sequence);
                emit({0xc1,0xe2,2, 0x03,0x17, 0xc1,0xe2,2, 0x03,0x16});
                emit({0x89,0x15}); displacement(sequence);
                emit({0xff,0x05}); displacement(count);
            }
            emit({0x8b,0x07,0x3b,0x06,0x0f,0x97,0xc0,0x1c,0,0x0f,0xbe,0xc0,0xc3});
        }
        return elf;
    }
    if (once_targets) {
        // Register the first RX body as an exit hook too. Registration must
        // not run it or authorize a synchronous call under the once ABI.
        constexpr uint64_t flag = 0x4100, log = flag + 4, first = 0x1800;
        emit({0x48,0x8d,0x3d}); displacement(first);
        call(on_exit);
        emit({0x41,0xbc,3,0,0,0}); // three requests at one site
        const auto repeat = pc;
        emit({0x48,0x8d,0x3d}); displacement(flag);
        emit({0x48,0x8d,0x35}); displacement(first);
        emit({0x48,0x8d,0x15}); displacement(log);
        // Select the retry body from the first callback's guest write.
        emit({0x8b,0x02, 0x83,0xe0,1, 0xc1,0xe0,6, 0x48,0x01,0xc6});
        call(once);
        emit({0x3b,0x05}); displacement(flag); // result agrees with publication
        emit({0x74,1,0xcc, 0x41,0xff,0xcc, 0x0f,0x85}); displacement(repeat);
        emit({0x8b,0x3d}); displacement(flag);
        emit({0x8b,0x35}); displacement(log);
        call(missing);
        for (uint8_t success : {0, 1}) {
            pc = first + success * 64;
            emit({0x48,0x09,0xd7, 0x74,1,0xcc}); // both outer arguments null
            emit({0xc1,0x26,4, 0x83,0x0e,uint8_t(success+1)}); // append 1 or 2
            // The fifth completed service lands inside the failed attempt.
            // atexit(nullptr) must not register anything.
            if (!success) {
                emit({0x56}); // align the stack
                call(on_exit);
                emit({0x5e});
            }
            emit({0xb8,success,0,0,0, 0xc3});
        }
        return elf;
    }

    if (core) {
        constexpr uint64_t flag = 0x4100, count = 0x4104, callback = 0x1800;
        emit({0xe9}); displacement(0x1500);
        pc = 0x1500;
        auto expect = [&](uint8_t result) {
            emit({0x83,0xf8,result,0x74,1,0xcc}); // cmp eax,result; je ok; int3
        };
        for (uint8_t result : {0, 1, 1}) {
            emit({0x48,0x8d,0x3d}); displacement(flag);
            emit({0x48,0x8d,0x35}); displacement(callback);
            emit({0x48,0x8d,0x15}); displacement(count);
            call(once);
            expect(result);
        }
        emit({0xbf,16,0,0,0});
        call(exception);
        emit({0x49,0x89,0xc4}); // r12 holds the exception payload across services
        auto payload = [&] { emit({0x4c,0x89,0xe7}); };
        payload(); call(retain);
        payload(); call(drop);
        payload();
        emit({0xbe,16,0,0,0, 0xba,42,0,0,0, 0xb9,16,0,0,0});
        call(fill);
        expect(0);
        emit({0x41,0x0f,0xb6,0x44,0x24,15}); // movzx eax,byte [r12+15]
        expect(42);
        payload(); call(drop);
        emit({0xbf,4,0,0,0, 0x48,0x8d,0x35}); displacement(0x4120);
        call(time);
        expect(0);
        emit({0x48,0x8d,0x3d}); displacement(0x4140); // expired absolute time
        call(xtime);
        expect(0);
        // (12 * 2^64 + 15) / 3 yields RDX:RAX = 4:5.
        emit({0xbf,15,0,0,0, 0xbe,12,0,0,0, 0xba,3,0,0,0, 0x31,0xc9});
        call(divide);
        expect(5);
        emit({0x48,0x83,0xfa,4, 0x74,1,0xcc});
        emit({0xbf,77,0,0,0, 0x31,0xd2});
        call(read);
        emit({0x48,0x89,0xc2, 0x8b,0x3d}); displacement(flag);
        emit({0x8b,0x35}); displacement(count);
        call(missing);
        pc = callback;
        // Check both null arguments, then return false once and true on retry.
        emit({0x48,0x09,0xd7, 0x74,1,0xcc}); // or rdi,rdx; jz ok; int3
        emit({0xff,0x06, 0x31,0xc0, 0x83,0x3e,2, 0x0f,0x94,0xc0, 0xc3});
        return elf;
    }

    if (plugins) {
        constexpr uint64_t log = 0x4100, result = 0x4104, output = 0x4108;
        constexpr uint64_t path = 0x4200, name_key = 0x4300, nid = 0x4320, optional = 0x4340;
        auto string_at = [&](size_t at, const auto& s) { std::memcpy(elf.bytes.data() + at, s, sizeof(s)); };
        string_at(path, "/app0/Media/Plugins/guest.prx");
        string_at(0x4240, "/app0/Media/Plugins/missing.prx");
        string_at(0x4280, "/app0/Media/Plugins/../Plugins/guest.prx");
        string_at(0x42c0, "/app0/Media/Plugins/other.prx");
        string_at(0x4380, "/app0/Media/Plugins/invalid.prx");
        string_at(name_key, "guestValue");
        string_at(nid, "ck9e4jAO4aQ");
        if (mode == "plugin-bundled") string_at(optional, "AccessInner");
        else string_at(optional, "optionalHook");
        if (!lookup_mode(mode)) elf.put(log, -1);
        emit({0xe9}); displacement(0x1600);
        pc = 0x1600;
        auto start = [&](uint64_t file) {
            emit({0x48, 0x8d, 0x3d}); displacement(file);
            plugin_args(log, result); call(load);
        };
        auto handle = [&] { emit({0x44, 0x89, 0xe7}); }; // edi = r12d
        auto unload = [&] { handle(); plugin_args(log, result); call(stop); };
        auto lookup = [&](uint64_t key) {
            handle();
            emit({0x48, 0x8d, 0x35}); displacement(key);
            emit({0x48, 0x8d, 0x15}); displacement(output);
            call(symbol);
        };
        auto invoke = [&] {
            emit({0x48, 0x8d, 0x35}); displacement(log);
            emit({0xff, 0x15}); displacement(output);
            emit({0x41, 0x01, 0xc6}); // accumulate guest results in r14d
        };
        if (lookup_mode(mode)) {
            constexpr uint64_t absent = 0x4240, other = 0x42c0, required = 0x43c0;
            string_at(required, "/app0/Media/Plugins/required.prx");
            string_at(0x4400, "kernel32.dll");
            string_at(0x4420, "GetTickCount");
            // Emit the same two pointer-length fields recognized by import_trace.py.
            // The actual calls use the path in RDI or the symbol in RSI.
            auto candidate = [&](uint64_t file, uint64_t key, bool loading) {
                auto length = [&](uint64_t at) {
                    return uint8_t(std::strlen(reinterpret_cast<const char*>(elf.bytes.data()+at)));
                };
                if (loading) plugin_args(log, result);
                else { emit({0x48,0x8d,0x15}); displacement(output); }
                emit({0x48,0x8d,0x3d}); displacement(file);
                emit({0x48,0x8d,0x35}); displacement(key);
                emit({0x48,0x89,0x3c,0x24, 0x48,0xc7,0x44,0x24,8,length(file),0,0,0});
                emit({0x48,0x89,0x74,0x24,16, 0x48,0xc7,0x44,0x24,24,length(key),0,0,0});
                if (loading) emit({0xbe,4,0,0,0}); // restore size after constructing the descriptor
                else handle();
                emit({0xc6,0x44,0x24,32,0});
                call(loading ? load : symbol);
            };
            auto check_result = [&](uint32_t expected) {
                emit({0x3d}); elf.put(pc, expected); pc += 4;
                emit({0x74,1,0xcc});
            };
            emit({0x48,0x83,0xec,48, 0x45,0x31,0xf6});
            candidate(absent, name_key, true); check_result(0x80020002);
            candidate(path, name_key, true); check_result(1);
            emit({0x41,0x89,0xc4, 0x41,0x89,0xc5}); // keep the first handle in r13d
            candidate(path, optional, false); check_result(0x80020003);
            candidate(path, name_key, false); check_result(0); invoke();
            candidate(other, name_key, true); check_result(2);
            emit({0x41,0x89,0xc4});
            candidate(other, name_key, false); check_result(0); invoke();
            unload(); check_result(0);
            emit({0x45,0x89,0xec}); // restore the first handle
            unload(); check_result(0);
            if (fatal) {
                candidate(required, name_key, true);
                emit({0x3d,2,0,2,0x80, 0x75,5}); // only ENOENT selects the guest's fatal branch
                call(fatal);
            }
            emit({0x8b,0x3d}); displacement(log);
            emit({0x44,0x89,0xf6}); // guest results = 14 + 24
            call(missing);
            pc = 0x1c00; // uncalled cross-platform code in the executable segment
            candidate(0x4400, 0x4420, true);
            emit({0xc3});
            return elf;
        }
        emit({0x45, 0x31, 0xf6, 0x41, 0xbc, 0xff, 0xff, 0xff, 0xff});
        lookup(name_key); // invalid handle
        start(0x4240);
        start(0x4280);
        start(0x4380); // invalid finalizer must reject before any guest calls
        start(path); // fail after touching module-local state
        emit({0x44, 0x8b, 0x3d}); displacement(result); // save DT_INIT result in r15d
        emit({0x31, 0xc0, 0x89, 0x05}); displacement(log); // permit successful initialization
        start(path);
        emit({0x41, 0x89, 0xc4}); // r12d = handle
        start(path);
        start(0x42c0);
        emit({0x41, 0x89, 0xc5}); // r13d = other handle
        auto swap = [&] { emit({0x45, 0x87, 0xec}); }; // xchg r12d,r13d
        lookup(name_key);
        lookup(optional); // missing optional hook must preserve the previous output
        invoke();
        unload(); // a reference remains
        swap();
        lookup(name_key);
        invoke();
        swap();
        lookup(nid);
        invoke();
        unload();
        lookup(name_key);
        unload();
        swap();
        unload();
        swap();
        start(path);
        emit({0x41, 0x89, 0xc5}); // r13d = new handle
        lookup(name_key); // original handle stays stale even after reload
        emit({0x45, 0x89, 0xec});
        lookup(name_key);
        invoke();
        unload();
        emit({0x8b, 0x3d}); displacement(log);
        emit({0x44, 0x89, 0xf6, 0x44, 0x89, 0xfa}); // aggregate and failed DT_INIT result
        if (mode == "plugin-bundled") { emit({0x8b, 0x0d}); displacement(support_log); }
        call(missing);
        return elf;
    }

    if (agc_session) {
        // Add a separate data segment. The guest copies its own programs and
        // packet to one explicitly reserved, shared direct-memory page.
        elf.bytes.resize(0x10000);
        elf.segment(1, 6, 0xc000, 0x4000, split ? 0x8000 : 0x4000);
        constexpr uint64_t packet = 0xc000, physical = 0xc010, output = 0xc018;
        constexpr uint64_t data = 0xd000, page = 0x4000, base = 0x4100000000;
        constexpr uint64_t fail = 0x1f00;
        elf.bytes[fail] = 0xcc;
        elf.put(packet, base);
        elf.put(packet + 8, 8u);
        // The release carries both relocated program register values.
        elf.put(data, std::array<uint32_t, 8>{0xc0064900, 0x528, 0x40000000,
                                             0x800, uint32_t(base >> 32), 0, 0, 0});
        emit({0xe9}); displacement(0x1600);
        pc = 0x1600;
        auto require_equal = [&] { emit({0x0f, 0x85}); displacement(fail); };
        auto checked_call = [&](uint64_t target) {
            call(target);
            emit({0x85, 0xc0}); // test eax,eax
            require_equal();
        };
        auto edi = [&](uint32_t n) { emit({0xbf}); elf.put(pc,n); pc += 4; };
        auto esi = [&](uint32_t n) { emit({0xbe}); elf.put(pc,n); pc += 4; };
        auto arg = [&](uint64_t at) { emit({0x48,0x8d,0x3d}); displacement(at); };
        if (split) {
            // Keep packet storage writable and protect the adjacent BSS page.
            arg(0x10000); esi(page);
            emit({0xba,0x11,0,0,0});
            checked_call(protect);
        }
        edi(0); esi(multi ? 13 : 7);
        checked_call(agc_init);
        edi(page); esi(page);
        emit({0x31,0xd2,0x48,0x8d,0x0d}); displacement(physical); // type 0, rcx=&physical
        checked_call(allocate);
        const bool anywhere = multi && iterations == 3;
        if (anywhere) {
            elf.put(packet, base - page); // unaligned hint, no prior virtual reservation
            arg(packet); esi(page);
            emit({0xba,0xf3,0,0,0,0x31,0xc9,0x4c,0x8b,0x05}); displacement(physical);
            emit({0x41,0xb9,0,0,0x20,0}); // r9d=2 MiB alignment
        } else {
            arg(packet); esi(page);
            emit({0xba,0x10,0,0,0,0x31,0xc9}); // fixed reservation, default alignment
            checked_call(reserve);
            arg(packet); esi(page);
            emit({0xba,0x33,0,0,0,0xb9,0x10,0,0,0,0x4c,0x8b,0x05}); displacement(physical);
            emit({0x45,0x31,0xc9}); // r9d=0
        }
        checked_call(map);
        emit({0x48,0x8b,0x3d}); displacement(packet);
        if (anywhere) {
            emit({0x48,0xb8}); elf.put(pc,base); pc += 8;
            emit({0x48,0x39,0xc7}); // cmp rdi,rax
            require_equal();
        }
        emit({0x48,0x8d,0x35}); displacement(data);
        emit({0xb9,0xc0,0,0,0,0xf3,0xa5}); // copy 0x300 bytes with rep movsd
        if (multi) {
            const auto& [memset_cb, defaults, update, dcbs, agr, acbs] = auxiliary;
            constexpr uint64_t dcb = 0xc040, pattern = 0xc080, cx = 0xc090, interp = 0xc098;
            constexpr uint64_t addresses = 0xc0a0, lengths = 0xc0b0;
            auto rsi = [&](uint64_t at) { emit({0x48,0x8d,0x35}); displacement(at); };
            auto rdx = [&](uint64_t at) { emit({0x48,0x8d,0x15}); displacement(at); };
            elf.put(data + 20, 99u); // the second buffer releases over the first two pattern words
            // The negative control replaces only the second buffer with
            // DRAW_INDEX_AUTO. The first write must not retire on its own.
            if (iterations == 2) elf.put(data, std::array<uint32_t, 3>{0xc0012d00, 3, 2});
            elf.put(dcb, std::array<uint64_t, 7>{base+32, base+64, base+32, base+64});
            elf.put(pattern, std::array<uint32_t, 4>{1,2,3,4});
            elf.put(addresses, std::array<uint64_t, 2>{base+32, base});
            elf.put(lengths, std::array<uint32_t, 2>{8,8});
            arg(dcb);
            emit({0x48,0xbe}); elf.put(pc, base+0x800); pc += 8;
            rdx(pattern); emit({0xb9,16,0,0,0});
            call(memset_cb);
            emit({0x48,0x3b,0x05}); displacement(dcb); require_equal(); // returned packet address
            arg(cx); esi(1); emit({0xba,2,0,0,0,0x31,0xc9});
            checked_call(defaults);

            // Match a high-half input to output channel 3 in the mapped producer.
            elf.put(data+0x100+56, base+0x160);
            elf.put(data+0x100+86, uint16_t{1});
            elf.put(data+0x160, 0x00200305u);
            elf.put(data+0x200+48, base+0x260);
            elf.put(data+0x200+80, 1u);
            elf.put(data+0x260, 0x80200005u);
            arg(interp);
            emit({0x48,0xbe}); elf.put(pc, base+0x100); pc += 8;
            emit({0x48,0xba}); elf.put(pc, base+0x200); pc += 8;
            checked_call(update);
            for (auto target : {dcbs, agr, acbs}) {
                if (target == acbs) {
                    edi(0x20); rsi(addresses); rdx(lengths); emit({0xb9,2,0,0,0});
                } else {
                    arg(addresses); rsi(lengths); emit({0xba,2,0,0,0});
                }
                checked_call(target);
                emit({0x48,0x8b,0x05}); displacement(packet);
                emit({0x8b,0x90,0,8,0,0, 0x83,0xfa,99}); require_equal();
                emit({0x8b,0x88,12,8,0,0, 0x83,0xf9,4}); require_equal();
                // Clear both checked words so a subsequent no-op cannot pass.
                emit({0x31,0xff, 0x89,0xb8,0,8,0,0, 0x89,0xb8,12,8,0,0});
            }
            emit({0x8b,0x3d}); displacement(cx);
            emit({0x8b,0x35}); displacement(interp+4);
            call(missing);
            emit({0xcc}); // No fallthrough into the padding before the failure trap.
            return elf;
        }
        for (uint32_t i = 0; i < 2; ++i) {
            const auto header = 0xc100 + i * 0x100, offset = 0x100 + i * 0x100;
            const auto reg = i ? 8u : 0x20cu; // pixel and compute program pairs
            elf.put(header, 0x34333231u);
            elf.put(header + 4, 0x18u);
            elf.put(header + 32, 64ull);
            elf.put(header + 64, 112u);
            elf.put(header + 68, 8u);
            elf.bytes[header + 90] = i;
            elf.bytes[header + 92] = 2;
            elf.put(header + 96, reg);
            elf.put(header + 104, reg + 1);
            elf.put(data + offset, 0x7e000280u + i); // v_mov_b32 v0, i
            elf.put(data + offset + 4, 0xbf810000u); // s_endpgm
            arg(output);
            emit({0x48,0x8d,0x35}); displacement(header);
            emit({0x48,0xba}); elf.put(pc, base + offset); pc += 8;
            checked_call(shader);
            emit({0x8b,0x05}); displacement(header + 100);
            emit({0x48,0x8b,0x3d}); displacement(packet);
            emit({0x89,0x47,uint8_t(20 + 4*i)}); // write relocated LO into release
        }
        constexpr uint64_t handle = 0x4200, result = 0x4210, worker = 0x1500;
        if (continuation) {
            // Keep a worker runnable across the first retirement. Its three
            // guest calls and final result expose skipped or repeated effects.
            const auto resume = pc;
            pc = worker;
            emit({0x53,0x48,0x89,0xfb}); // push rbx; mov rbx,rdi
            for (int i = 0; i < 3; ++i) {
                emit({0x31,0xff});
                call(on_exit);
                emit({0x48,0xff,0xc3});
            }
            emit({0x48,0x89,0xd8,0x5b,0xc3});
            pc = resume;
            arg(handle);
            emit({0x31,0xf6,0x48,0x8d,0x15}); displacement(worker);
            emit({0xb9,7,0,0,0,0x45,0x31,0xc0});
            checked_call(create);
        }
        arg(packet);
        checked_call(submit);
        emit({0x48,0x8b,0x3d}); displacement(packet);
        emit({0x48,0xb8});
        elf.put(pc, ((base + 0x100) >> 8) | (((base + 0x200) >> 8) << 32));
        pc += 8;
        emit({0x48,0x39,0x87,0,8,0,0}); // compare the published 64-bit label
        require_equal();
        if (continuation) {
            // Clear the label before retiring the second release.
            emit({0x48,0xc7,0x87,0,8,0,0,0,0,0,0});
            arg(packet);
            checked_call(submit);
            emit({0x48,0x8b,0x3d}); displacement(packet);
            emit({0x48,0x83,0xbf,0,8,0,0,0,0x0f,0x84}); displacement(fail);
            emit({0x48,0x8b,0x3d}); displacement(handle);
            emit({0x48,0x8d,0x35}); displacement(result);
            checked_call(finish);
            emit({0x48,0x8b,0x05}); displacement(result);
            emit({0x48,0x83,0xf8,10});
            require_equal();
        }
        if (pixels) {
            // Software-render a 2x2 RGBA gradient into fresh direct memory.
            // Red comes from the joined worker, green from the second release.
            emit({0x48,0x8b,0x3d}); displacement(packet);
            emit({0x8b,0x97,0,8,0,0, 0xc1,0xe2,8, 0x09,0xd0}); // eax |= label << 8
            emit({0x0d,0,0,0,0xff}); // opaque
            for (unsigned i = 0; i < 4; ++i) {
                emit({0x89,0x87}); elf.put(pc, 0x900u + 4*i); pc += 4;
                emit({0x05,0,0,0x20,0}); // advance blue
            }
            // Expose both rows through the ordinary validation call record.
            emit({0x48,0x8b,0xb7,8,9,0,0, 0x48,0x8b,0xbf,0,9,0,0});
        }
        if (reject) {
            // Preserve the owned label and command range. Only the reserved word is invalid.
            emit({0x48,0x8b,0x3d}); displacement(packet);
            emit({0xc7,0x47,0x1c,1,0,0,0});
            arg(packet);
            checked_call(submit);
        }
        call(missing); // only reached after both relocations and retirement
        if (continuation) emit({0xc3});
        return elf;
    }
    if (clock) {
        // Expose both TSC samples to validation through the final import.
        call(tsc);
        emit({0x49, 0x89, 0xc4, 0xbf}); // mov r12,rax; mov edi,microseconds
        elf.put(pc, iterations);
        pc += 4;
        call(sleep);
        call(tsc);
        if (mode == "timeout") {
            // Fault only when at least one millisecond of guest ticks elapsed.
            emit({0x4c, 0x29, 0xe0, 0x48, 0x3d}); // sub rax,r12; cmp rax,imm32
            elf.put(pc, uint32_t(1596301));
            pc += 4;
            emit({0x72, 5, 0x31, 0xc0, 0x48, 0x8b, 0x00}); // jb short; read [0]
            call(missing);
            return elf;
        }
        emit({0x4c, 0x89, 0xe7, 0x48, 0x89, 0xc6}); // mov rdi,r12; mov rsi,rax
        call(missing);
        return elf;
    }
    if (reopen) {
        // Reopen the exact startup image. A second file on disk alone must
        // not make it eligible, even when it has an identical export.
        emit({0xe9}); displacement(0x1600);
        pc = 0x1600;
        constexpr uint64_t log = 0x4100, output = 0x4108;
        auto start = [&](uint64_t at, const auto& path, uint32_t expected) {
            std::memcpy(elf.bytes.data() + at, path, sizeof(path));
            emit({0x48,0x8d,0x3d}); displacement(at);
            plugin_args(log, log+4);
            expect(plugin_load, expected);
        };
        start(0x4200, "/app0/Media/Modules/other.prx", 0x80020002);
        start(0x4140, "/app0/Media/modules/outer.prx", 0x80020002);
        start(0x4180, "Media/Modules/outer.PRX", 0x80020002);
        start(0x4240, "/app0/Media/Modules/OutEr.prx", 1);
        start(0x4280, "Media/Modules/outer.prx", 1);
        auto unload = [&] {
            emit({0xbf,1,0,0,0});
            plugin_args(log, log+4);
            expect(plugin_stop, 0);
        };
        auto find = [&](uint32_t expected) {
            constexpr char key[] = "AccessOuter";
            std::memcpy(elf.bytes.data()+0x42c0, key, sizeof(key));
            emit({0xbf,1,0,0,0, 0x48,0x8d,0x35}); displacement(0x42c0);
            emit({0x48,0x8d,0x15}); displacement(output);
            expect(resolve, expected);
        };
        unload();
        find(0);
        emit({0xff,0x15}); displacement(output);
        emit({0x83,0xf8,12,0x74,1,0xcc}); // original constructor state
        unload();
        find(0x80020003); // stale handle
        // The static binding and TLS below must still work.
    }
    if (dependencies) {
        emit({0x48, 0x8d, 0x3d}); displacement(tls_index);
        call(tls_get_addr);
        emit({0x49, 0x89, 0xc5, 0xc6, 0x00, 77}); // save and dirty main TLS
        call(access);
        emit({0x89, 0xc7, 0x49, 0x8b, 0x75, 0}); // edi=init result, rsi=main TLS
        if (heap) {
            emit({0x44, 0x8b, 0x05}); displacement(0x4500); // r8d=initializer count after CRT
        }
        call(missing);
        if (heap) {
            emit({0x0f, 0x0b}); // the diagnostic import must not return
            pc = 0x1500;
            emit({0x48, 0x8d, 0x05}); displacement(0x4500);
            emit({0xff, 0x00}); // ++count
            emit({0x48, 0x89, 0x05}); displacement(0x4508);
            emit({0xc3});
            pc = 0x1520;
            emit({0x48, 0x8b, 0x05}); displacement(0x4508);
            emit({0xc3});
        }
        return elf;
    }
    if (recycle) {
        // Repeatedly create a joinable worker and verify its return value
        // inside the guest before issuing the next request. The child uses
        // the launcher-provided stack, callback trap and fresh RDI.
        constexpr uint64_t worker = 0x1500, fail = 0x1540, handle = 0x4200, result = 0x4210;
        auto lookup = [&] {
            emit({0x48, 0x8d, 0x3d}); displacement(tls_index);
            call(tls_get_addr);
        };
        if (tls) {
            lookup();
            emit({0x49, 0x89, 0xc5, 0xc6, 0x00, 77}); // save pointer in r13, change main tdata
        }
        constexpr uint64_t word = 0x4220;
        auto sync = [&](uint8_t op, uint8_t value) {
            emit({0x48,0x8d,0x3d}); displacement(word);
            emit({0xbe,op,0,0,0, 0xba,value,0,0,0, 0x31,0xc9, 0x45,0x31,0xc0});
            expect(umtx, 0);
        };
        const auto parent = pc;
        pc = worker;
        if (tls) {
            emit({0x57}); // save worker argument
            lookup();
            emit({0x48, 0x83, 0x38, 42, 0x0f, 0x85}); displacement(fail); // fresh tdata
            emit({0x48, 0x83, 0x78, 8, 0, 0x0f, 0x85}); displacement(fail); // zero tbss
            emit({0xc6, 0x40, 8, 1, 0x58, 0xc3}); // dirty tbss, pop rax, ret
        } else {
            // In the single-child control, keep the parent parked across budgets.
            if (iterations == 1) emit({0xb9,0,0,2,0, 0xff,0xc9, 0x75,0xfc});
            if (address_wait) {
                emit({0x57, 0x48,0xff,0x05}); displacement(word); // save arg and publish one
                sync(3, 1); // wake one matching waiter
                emit({0x5f});
            }
            emit({0x48, 0x89, 0xf8, 0xc3}); // mov rax,rdi; ret
        }
        pc = parent;
        elf.bytes[fail] = 0xcc; // forbidden trap on any mismatch
        auto check_zero = [&] { emit({0x85, 0xc0, 0x0f, 0x85}); displacement(fail); };
        emit({0x41, 0xbc}); elf.put(pc, iterations); pc += 4; // mov r12d,iterations
        const auto repeat = pc;
        emit({0x48, 0x8d, 0x3d}); displacement(handle); // lea rdi,[handle]
        emit({0x31, 0xf6, 0x48, 0x8d, 0x15}); displacement(worker); // xor esi,esi; lea rdx,[worker]
        emit({0x4c, 0x89, 0xe1, 0x45, 0x31, 0xc0}); // mov rcx,r12; xor r8d,r8d
        call(create);
        check_zero();
        if (address_wait) {
            sync(2, 0);
            emit({0x48,0x8b,0x05}); displacement(word);
            emit({0x48,0x83,0xf8,1}); // publication must precede return
            emit({0x0f,0x85}); displacement(fail);
            sync(2, 0); // the value now differs, so this cannot block
        }
        emit({0x48, 0x8b, 0x3d}); displacement(handle); // mov rdi,[handle]
        emit({0x48, 0x8d, 0x35}); displacement(result); // lea rsi,[result]
        call(join);
        check_zero();
        emit({0x4c, 0x39, 0x25}); displacement(result); // cmp [result],r12
        emit({0x0f, 0x85}); displacement(fail);
        emit({0x41, 0xff, 0xcc, 0x0f, 0x85}); displacement(repeat);
        if (tls) {
            // Publish original and repeated pointers, main tdata and tbss.
            lookup();
            emit({0x4c, 0x89, 0xef, 0x48, 0x89, 0xc6, 0x48, 0x8b, 0x10, 0x48, 0x8b, 0x48, 8});
        } else {
            emit({0x48, 0x8b, 0x3d}); displacement(handle);
        }
        call(missing);
        if (address_wait) emit({0x0f,0x0b}); // no fallthrough into DT_INIT
        return elf;
    }
    if (archive) {
        constexpr char path[] = "/app0/test.pack";
        std::memcpy(elf.bytes.data() + 0x4200, path, sizeof(path));
        emit({0x48, 0x8d, 0x3d}); displacement(0x4200); // rdi = path
        emit({0x31, 0xf6, 0x31, 0xd2});
        call(open_file);
        emit({0x89, 0xc7, 0x48, 0x8d, 0x35}); displacement(0x4300);
        emit({0xba, 4, 0, 0, 0, 0xb9, 37, 0, 0, 0}); // four bytes at offset 37
        call(pread_file);
        // Report guest-observed bytes and returned count at the known stop.
        emit({0x89, 0xc6, 0x8b, 0x3d}); displacement(0x4300);
        call(missing);
        return elf;
    }
    if (mode == "worker") {
        // Null output and entry. The kernel provider returns EINVAL.
        emit({0x31, 0xff, 0x31, 0xf6, 0x31, 0xd2});
        call(create);
    }
    // atexit(nullptr) succeeds without adding a registration. Pass the
    // decreasing counter in RSI to verify the order of retained calls.
    emit({0x41, 0xbc}); // mov r12d, iterations
    elf.put(pc, iterations);
    pc += 4;
    if (mode == "preserved") {
        // Only the additional SysV bank changes between these imports.
        const auto repeat = pc;
        emit({0x44,0x89,0xe3, 0x45,0x89,0xe5, 0x45,0x89,0xe6, 0x45,0x89,0xe7}); // copy r12d
        emit({0x31,0xff, 0x31,0xc0}); // null callback and stable eax
        call(on_exit);
        emit({0x41,0xff,0xcc, 0x0f,0x85}); // dec r12d; jnz repeat
        displacement(repeat);
        emit({0x31,0xdb, 0x45,0x31,0xed, 0x45,0x31,0xf6, 0x45,0x31,0xff}); // zero remaining counters
        emit({0x48,0x8b,0x00}); // read [0] after atexit returns zero
        return elf;
    }
    auto mirror = [&] {
        // Mirror the counter in all remaining exposed GPRs except the
        // stack and the required null callback argument.
        emit({0x89,0xf0, 0x89,0xf1, 0x89,0xf2, 0x89,0xf5}); // eax, ecx, edx, ebp
        emit({0x41,0x89,0xf0, 0x41,0x89,0xf1, 0x41,0x89,0xf3}); // r8d, r9d, r11d
    };
    const auto loop = pc;
    emit({0x31, 0xff, 0x44, 0x89, 0xe6}); // xor edi,edi; mov esi,r12d
    if (mode == "fault") mirror();
    if (mode != "slices") call(on_exit); // CPU-only loop for budget tracing
    emit({0x41, 0xff, 0xcc, 0x0f, 0x85}); // dec r12d; jnz loop
    displacement(loop);
    if (mode == "fallback") {
        // LAHF runs in Unicorn. Expose the flags from CMP to the final import.
        emit({0x39, 0xc0, 0x9f, 0x0f, 0xb6, 0xf4}); // cmp eax,eax; lahf; movzx esi,ah
    }
    if (mode == "fault") {
        emit({0x44, 0x89, 0xe6}); // expose the terminal count in esi
        mirror();
        emit({0xbf, 1, 0, 0, 0, 0x48, 0x8b, 0x00}); // mov edi,1; read [0]
    }
    emit({0xbf, 1, 0, 0, 0}); // mov edi,1 (non-executable callback)
    call(mode == "invalid" ? on_exit : missing);
    // Bound the potential return path before the next section of data.
    if (mode == "static") emit({0xc3});
    return elf;
}

void write_image(const std::filesystem::path& path, const Elf& image) {
    std::ofstream out(path, std::ios::binary);
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out.write(reinterpret_cast<const char*>(image.bytes.data()), image.bytes.size());
    out.close();
}
}

int main(int argc, char** argv) try {
    if (argc < 3 || argc > 4) return 2;
    std::string_view mode = argc == 4 ? argv[3] : "";
    const bool bundled = mode == "plugin-bundled";
    const bool entry_overlap = mode == "entry-overlap";
    if (entry_overlap) mode = "dependencies";
    if (!mode.empty() && !scalar_mode(mode) && mode != "invalid" && mode != "worker" && mode != "preserved" && mode != "fault" && mode != "archive" &&
        mode != "indirect" && mode != "recycle" && mode != "address-wait" && mode != "tls" && mode != "dependencies" && mode != "heap-dependency" && mode != "reopen-dependency" && mode != "plugin" && !bundled && !lookup_mode(mode) && !libc_mode(mode) &&
        mode != "sort-hit" && mode != "sort-miss" && mode != "sort-mixed" &&
        mode != "sort-proof" && mode != "sort-native" && mode != "sort-effects" && mode != "search-proof" && mode != "search-effects" &&
        mode != "search-guards" && mode != "search" && mode != "search-tail" && mode != "kernel-clock" &&
        mode != "core" && mode != "once-targets" && mode != "platform" &&
        mode != "offline" && mode != "pathless-offline" && mode != "dialogs" && mode != "net-plugin" && mode != "clock" && mode != "timeout" && mode != "agc-multi" && mode != "graphics" && mode != "graphics-pixels" && mode != "graphics-reject" && mode != "graphics-split" && mode != "slices" && mode != "static" && mode != "fallback") return 2;
    uint32_t iterations{};
    std::string_view n = argv[2];
    const auto end = n.data() + n.size();
    auto result = std::from_chars(n.data(), end, iterations);
    if (result.ec != std::errc{} || result.ptr != end || !iterations) return 2;
    const std::filesystem::path root(argv[1]);
    if (!std::filesystem::create_directory(root)) return 2;
    std::filesystem::create_directory(root / "sce_module");
    std::filesystem::create_directory(root / "sce_sys");
    if (!(std::ofstream(root / "sce_sys/param.json") << "{}")) return 1;
    write_image(root / "sce_module/libc.prx", scoped_fixture::libc_image(true));
    if (mode == "platform" || mode == "dialogs" || mode == "net-plugin") {
        std::filesystem::create_directories(root / "Media/Plugins");
        write_image(root / "Media/Plugins/guest.prx", plugin(mode == "dialogs" ? Plugin::dialogs :
              mode == "net-plugin" ? Plugin::network : Plugin::platform));
    }
    if (mode == "plugin" || bundled || lookup_mode(mode)) {
        std::filesystem::create_directories(root / "Media/Plugins");
        if (bundled) write_image(root / "sce_module/inner.prx", plugin(Plugin::support));
        auto guest = plugin(bundled ? Plugin::importer : Plugin::guest);
        write_image(root / "Media/Plugins/guest.prx", guest);
        write_image(root / "Media/Plugins/other.prx", plugin(Plugin::other));
        if (!lookup_mode(mode)) {
            guest.put(0x8840, 0x4010ull); // finalizer points to writable storage
            write_image(root / "Media/Plugins/invalid.prx", guest);
        }
    }
    if (mode == "dependencies" || mode == "heap-dependency" || mode == "reopen-dependency") {
        const auto modules = root / "Media/Modules";
        std::filesystem::create_directories(modules);
        write_image(modules / "outer.prx", dependency(true, mode == "heap-dependency"));
        write_image(modules / "inner.prx", dependency(false));
        if (mode == "reopen-dependency") write_image(modules / "other.prx", dependency(true));
    }
    auto main = app(iterations, mode);
    if (entry_overlap) {
        // The loader cannot move an entry LOAD out of the primary heap.
        const auto ph = 64 + main.bytes[56] * 56;
        main.segment(1, 6, 0, 0, 4096);
        main.put(ph + 16, 0x50000000ull - 0x800000);
    }
    write_image(root / "eboot.bin", main);
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
