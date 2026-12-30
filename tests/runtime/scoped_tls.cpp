#include "scoped_entry_fixture.hpp"
#include "scoped_entry.hpp"
#include "runtime/generated_startup.hpp"
#include "runtime/startup.hpp"
#include "runtime/tls_resolver.hpp"
#include "scoped_workers.hpp"
#include "startup_mapping.hpp"

#include <bit>
#include <iostream>

using namespace ps5;
using namespace ps5::runtime;
using namespace ps5::runtime::live_profile;

namespace {
constexpr uint64_t entry = 0x1000, data = 0x4000, descriptor = data + 0x100, slot = data + 0x200;
constexpr std::array<uint64_t, 3> alignment{16, 64, 8192};
constexpr uint64_t first_bias = services::Heap::base + services::Heap::capacity - entry;
constexpr uint64_t sparse = main_thread_fs - 2 * page - first_bias;
constexpr std::string_view resolver = "vNe1w4diLCs";

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

void rejects(std::string_view reason, auto operation) {
    try { operation(); }
    catch (const std::runtime_error& e) {
        if (reason == e.what()) return;
        throw;
    }
    throw std::runtime_error("expected TLS rejection");
}

// Every template contains its own relocated pointer and eight zero-fill bytes.
// Both PRXs can use DTPMOD64 and a lazy JUMP_SLOT with image-local suffixes.
auto image(unsigned i, bool import_resolver = false) {
    scoped_fixture::Elf elf(i ? 0xfe18 : 0xfe10);
    elf.put(24, entry);
    elf.segment(1, 5, entry, page, page);
    elf.segment(1, 6, data, page, page);
    elf.segment(1, 4, 0x7000, 0x4000, 0x4000);
    elf.segment(7, 4, data, 8, 16);
    elf.put(64 + 3 * 56 + 48, alignment[i]);
    elf.put(data + 8, UINT64_MAX); // Not part of the template.
    elf.put(0x9000, std::array<uint64_t, 6>{data, 8, entry, descriptor, 16, 0});
    uint32_t length = 1, symbols = 1;
    auto text = [&](std::string s) {
        const auto start = length;
        std::memcpy(elf.bytes.data() + 0x7000 + start, s.c_str(), s.size() + 1);
        length += s.size() + 1;
        return start;
    };
    std::vector<uint64_t> tags;
    uint64_t calls = 0;
    auto request = [&](std::string name, uint64_t id, std::string symbol) {
        const auto offset = text(name);
        tags.insert(tags.end(), {1, text(name + ".prx"), 0x61000045, (id << 48) + (257ull << 32) + offset,
                                 0x61000049, (id << 48) + (1ull << 32) + offset});
        elf.put(0x7400 + symbols * 24, text(symbol));
        elf.bytes[0x7404 + symbols * 24] = 0x12;
        elf.put(0x9100 + calls * 24, slot + calls * 8);
        elf.put(0x9108 + calls * 24, (uint64_t{symbols++} << 32) | 7);
        ++calls;
    };
    if (!i) {
        request("first", 1, "TlsAccessor#B#B");
        request("second", 2, "TlsAccessor#C#C");
    } else {
        // The first PRX's zero-fill page initially ends at FS minus one page.
        // The second PRX's 8 KiB TLS alignment grows the template into it.
        elf.segment(1, 6, 0, 0, page);
        elf.put(64 + 4 * 56 + 16, sparse);
        const auto name = text(i == 1 ? "first" : "second");
        tags = {0x61000043, (257ull << 32) + name, 0x61000047, (1ull << 32) + name};
        elf.put(0x7400 + symbols++ * 24, text("TlsAccessor#A#A"));
        elf.put(0x741c, 0x10012u); // Defined STT_FUNC.
        elf.put(0x7420, entry);
        if (import_resolver) request("libkernel", i + 2, std::string(resolver) + (i == 1 ? "#D#D" : "#E#E"));
    }
    // Each thread takes a different path through the relocated slots in main
    // and its respective PRX. Both paths reach the same resolver.
    if (calls) {
        for (uint64_t n = 0; n < calls; ++n) {
            const auto pc = entry + n * 16;
            elf.put(pc, uint16_t{0x25ff});
            elf.put(pc + 2, int32_t(slot + n * 8 - pc - 6));
        }
        tags.insert(tags.end(), {23, 0x9100, 2, calls * 24, 20, 7});
    } else elf.bytes[entry] = 0xc3;
    elf.put(0x7800, 1u);
    elf.put(0x7804, symbols);
    tags.insert(tags.end(), {5, 0x7000, 10, length, 6, 0x7400, 11, 24, 4, 0x7800,
                             7, 0x9000, 8, i == 1 || import_resolver ? 48ull : 24ull, 9, 24, 0, 0});
    const auto size = tags.size() * sizeof(uint64_t);
    std::memcpy(elf.bytes.data() + 0x8000, tags.data(), size);
    elf.segment(2, 0, 0x8000, size, size);
    return std::move(elf.bytes);
}
}

int main() try {
    const GeneratedImages files{{"eboot.bin", image(0)}, {"Media/Modules/first.prx", image(1, true)},
                                {"Media/Modules/second.prx", image(2, true)}};
    auto options = provider_catalog(session_providers(nullptr));
    auto link = [&](const GeneratedImages& images) {
        auto read = [&](std::string_view name) -> std::optional<std::vector<uint8_t>> {
            if (auto it = images.find(name); it != images.end()) return it->second;
            return std::nullopt;
        };
        auto plan = loader::plan_typed("eboot.bin", read, options);
        if (!plan.blockers.empty()) throw std::runtime_error(plan.blockers.front());
        check(plan.modules.size() == 3, "missing TLS library");
        return plan;
    };
    const auto plan = link(files);
    check(plan.modules[1].bias + sparse == main_thread_fs + page, "first PRX did not clear main TLS");
    const std::vector<std::string> gate{"native_tls_resolver_unverified"};
    auto blocked = [&](const loader::Plan& bad) {
        check(startup_blockers(bad, scoped_tls_trap) == gate, "wrong TLS gate diagnostic");
    };
    auto mutate = [&](auto change) {
        auto bad = plan;
        change(bad);
        blocked(bad);
    };
    auto provider = [](auto& p) -> auto& {
        auto it = std::ranges::find(p.bindings, std::string(resolver) + "#D#D", &loader::Binding::symbol);
        check(it != p.bindings.end(), "missing resolver import");
        return *it;
    };
    const auto& binding = provider(plan);
    check(binding.selected && binding.decision == loader::BindingDecision::bound &&
          binding.selected->source == loader::ProviderSource::runtime && !binding.deferred,
          "unbound TLS resolver");
    check(startup_blockers(plan) == gate, "unscoped startup accepted TLS");
    check(startup_blockers(plan, scoped_tls_trap).empty(), "TLS gate did not clear");
    rejects("native_dependency_startup_unverified", [&] {
        verify_native_process(plan, files.at("eboot.bin"), {.tls_resolver = scoped_tls_trap});
    });
    auto verify = [&](const NativeDependencies& deps) {
        verify_native_process(plan, files.at("eboot.bin"), {.tls_resolver = scoped_tls_trap}, &deps);
    };
    auto deps = files;
    deps.erase("Media/Modules/second.prx");
    rejects("native_dependency_startup_unverified", [&] { verify(deps); });
    deps = files;
    deps.at("Media/Modules/second.prx")[0] = 0;
    rejects("native_image_mismatch", [&] { verify(deps); });

    // A dependency must precede the importer and be reachable from main.
    auto graph = plan;
    graph.modules.front().module.init = entry + 0x100;
    auto order = [&] { return loader::initializer_plan(graph, entry + 0x100, true); };
    check(order().back().owner == loader::InitializerOwner::entry, "wrong CRT owner");
    std::swap(graph.initialization.front(), graph.initialization.back());
    rejects("invalid_initialization_order", order);
    std::swap(graph.initialization.front(), graph.initialization.back());
    graph.modules.front().module.candidates.clear();
    graph.modules.front().module.dependencies.clear();
    rejects("native_dependency_startup_unverified", order);

    const auto libc = scoped_fixture::libc_image(true);
    const services::NativeObjects objects(libc.bytes, object_base);
    check(scoped_detail::verified_traps(plan, objects) == std::set<uint64_t>{scoped_tls_trap},
          "unexpected shared traps");
    auto forged = plan;
    auto guest = std::ranges::find(forged.bindings, "TlsAccessor#B#B", &loader::Binding::symbol);
    check(guest != forged.bindings.end() && guest->selected, "missing guest import");
    auto reject_guest = [&] { scoped_detail::verified_traps(forged, objects); };
    guest->provider = "Media/Modules/second.prx";
    rejects("invalid_scoped_guest_provider", reject_guest);
    guest->provider = "Media/Modules/first.prx";
    guest->value = ++guest->selected->address;
    rejects("invalid_scoped_guest_provider", reject_guest);
    mutate([](auto& p) { p.modules[1].module.tls.reset(); });
    mutate([](auto& p) { p.modules[2].module.tls->align = 3; });
    mutate([](auto& p) { ++p.modules[0].module.tls->offset; });
    mutate([](auto& p) {
        auto it = std::ranges::find(p.bindings, 16, &loader::Binding::type);
        check(it != p.bindings.end(), "missing DTPMOD64");
        it->value = 3;
    });
    mutate([&](auto& p) { provider(p).selected.reset(); });
    mutate([&](auto& p) { provider(p).selected->source = loader::ProviderSource::guest; });
    mutate([&](auto& p) { provider(p).selected->identity.abi = 0; });
    mutate([&](auto& p) { provider(p).selected->identity.version = "258/1"; });
    mutate([&](auto& p) { provider(p).selected->identity.kind = loader::SymbolKind::data; });
    mutate([&](auto& p) {
        auto& b = provider(p);
        b.symbol[0] = 'X';
        p.modules[1].module.symbols[b.symbol_index].name = b.symbol;
        b.selected->identity.identifier = b.required.identifier = b.symbol;
    });
    mutate([&](auto& p) { provider(p).value = ++provider(p).selected->address; });
    mutate([](auto& p) { p.modules[1].native_imports.libraries.at(3).name = "libScePosix"; });
    auto elsewhere = files;
    elsewhere.at("Media/Modules/first.prx") = image(1);
    blocked(link(elsewhere));
    auto single = files;
    single.at("Media/Modules/second.prx") = image(2);
    check(startup_blockers(link(single), scoped_tls_trap).empty(), "single TLS importer blocked");
    for (auto& dep : options.native_dependencies)
        std::erase_if(dep.exports, [](const auto& e) { return e.nid == resolver; });
    const auto deferred = link(files);
    check(provider(deferred).deferred, "missing resolver should be deferred");
    blocked(deferred);

    auto engine = cpu::unicorn();
    for (const auto& m : plan.modules)
        for (const auto& s : m.module.segments)
            map_startup_segment(*engine, m.bias + s.vaddr, s, files.at(m.name), s.memsz);
    PreparedStartup startup;
    relocate(*engine, plan, startup, {}, scoped_tls_trap);
    check(startup.targets.size() == 1 && startup.targets.contains(scoped_tls_trap), "wrong TLS trap");
    engine->map(callbacks, page, 5);
    ScopedWorkers workers(*engine, plan.modules);
    const auto& layout = workers.tls_layout();
    install_native_tls(*engine, plan.modules, main_thread_fs, layout);
    const auto pc = plan.modules.front().bias + entry, arg = plan.modules[1].bias + descriptor;
    const auto main = engine->create({.rip = pc, .fs = main_thread_fs, .rdi = arg});
    ScopedWorkers::Worker worker;
    const auto second = plan.modules[2].bias + descriptor;
    check(!workers.create({}, {.rdi = arg + 16, .rdx = pc + 16, .rcx = second}, false, worker), "TLS worker creation");
    using Word = std::array<uint8_t, 8>;
    auto read = [&](uint64_t address) {
        Word bytes{};
        engine->read(address, bytes);
        return std::bit_cast<uint64_t>(bytes);
    };
    auto write = [&](uint64_t address, uint64_t value) { engine->write(address, std::bit_cast<Word>(value)); };
    auto run = [&](unsigned thread, uint64_t fs, unsigned id) {
        const auto event = engine->run(thread, 32, std::chrono::steady_clock::now() + std::chrono::seconds(2));
        check(event.reason == cpu::Reason::service && event.trap_pc == binding.value &&
              read(event.state.rdi) == id &&
              tls_get_addr(engine->memory(), layout, fs, event.state) == fs - alignment[id - 1],
              "wrong relocated TLS descriptor or thread");
    };
    run(main, main_thread_fs, 2);
    run(worker.thread, worker.fs, 3);
    auto resolve = [&](uint64_t fs, uint64_t id, uint64_t offset) {
        write(arg, id);
        write(arg + 8, offset);
        return tls_get_addr(engine->memory(), layout, fs, {.fs = fs, .rdi = arg});
    };
    for (auto fs : {main_thread_fs, worker.fs}) {
        for (size_t i = 0; i < plan.modules.size(); ++i) {
            const auto base = resolve(fs, i + 1, 0);
            check(base == fs - alignment[i] && read(base) == plan.modules[i].bias + entry &&
                  !read(base + 8) && resolve(fs, i + 1, 15) == base + 15, "invalid TLS template");
            write(base, fs + i);
            write(base + 8, fs - i);
            check(resolve(fs, i + 1, 0) == base && read(resolve(fs, i + 1, 8)) == fs - i, "unstable TLS");
        }
    }
    for (size_t i = 1; i <= 3; ++i)
        check(read(resolve(main_thread_fs, i, 0)) == main_thread_fs + i - 1, "TLS leaked between threads");
    for (auto id : std::array<uint64_t, 3>{0, 4, UINT64_MAX})
        rejects("invalid_tls_index", [&] { resolve(main_thread_fs, id, 0); });
    for (auto offset : std::array<uint64_t, 2>{16, UINT64_MAX})
        rejects("invalid_tls_index", [&] { resolve(main_thread_fs, 2, offset); });
    for (auto ptr : std::array<uint64_t, 4>{0, arg + 1, worker.fs + page - 8, UINT64_MAX - 7})
        rejects("invalid_tls_index", [&] {
            tls_get_addr(engine->memory(), layout, main_thread_fs, {.fs = main_thread_fs, .rdi = ptr});
        });
    write(arg + 8, 0);
    rejects("native_tls_uninitialized", [&] {
        tls_get_addr(engine->memory(), layout, main_thread_fs, {.fs = worker.fs, .rdi = arg});
    });
    write(worker.fs, main_thread_fs);
    rejects("native_tls_uninitialized", [&] { resolve(worker.fs, 2, 0); });
    constexpr uint64_t incomplete = 0x10000000;
    engine->map(incomplete, page, 6);
    write(incomplete, incomplete);
    rejects("native_tls_uninitialized", [&] { resolve(incomplete, 1, 0); });
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return std::string_view(e.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
