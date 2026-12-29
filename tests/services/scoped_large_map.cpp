#include "scoped_live.hpp"
#include "services/scoped_map.hpp"
#include "services/scoped_prt.hpp"

#include <string>

using namespace ps5;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("scoped_large_map failure at " + std::to_string(line));
}

void options() {
    auto parse = [](std::vector<std::string> flags, bool valid) {
        std::vector<char*> argv(3);
        for (auto& flag : flags) argv.push_back(flag.data());
        runtime::live_profile::Checkpoints opts;
        check(opts.parse(static_cast<int>(argv.size()), argv.data()) == valid);
        return opts;
    };
    constexpr auto large = "--large-mappings", extended = "--extended-mappings";
    auto automatic = [&](std::vector<std::string> flags) {
        auto opts = parse(flags, true);
        opts.apply_automatic_defaults();
        return opts;
    };
    check(!parse({}, true).automatic_direct);
    const auto defaults = automatic({});
    using Limit = services::ScopedSort::Limit;
    check(defaults.qsort_limit() == Limit::automatic);
    check(automatic({extended}).qsort_limit() == Limit::standard);
    check(automatic({large}).qsort_limit() == Limit::live);
    check(defaults.automatic_direct && defaults.extended_mappings && !defaults.large_mappings);
    check(!automatic({extended}).automatic_direct && !automatic({large}).automatic_direct);
    const auto load = automatic({"--native-checkpoint", "--checkpoint-load", "previous"});
    check(load.qsort_limit() == Limit::automatic);
    check(load.automatic_direct && load.extended_mappings);
    check(!automatic({extended, "--checkpoint-observe-from", "1"}).automatic_direct);
    check(automatic({"--native-checkpoint", "--checkpoint-save", "next", "--checkpoint-after-init"}).automatic_direct);
    parse({extended, "--native-checkpoint", "--checkpoint-load", "previous"}, false);
    parse({large, "--unicorn"}, false);
    parse({"--experimental-fexcore", large, "--validate-runtime"}, false);
    check(parse({"--native-arm64", large, "--validate-runtime"}, true).large_mappings);
    parse({large, large}, false);
    parse({extended, large}, false);
    parse({large, extended}, false);
    parse({large, "--checkpoint-load", "previous"}, false);
    parse({"--checkpoint-observe-from", "1", large}, false);
    parse({"--checkpoint-save", "next", large, "--checkpoint-after-init"}, false);
}

struct Archive {
    bool loading() const { return false; }
    void operator()(auto&) { throw std::logic_error("archive touched"); }
};

void sparse_maps(cpu::Engine& engine, bool automatic) {
    using namespace services;
    constexpr uint64_t page = ScopedDirect::page, slot = 0x100000, align = 65536;
    constexpr uint64_t first = 1256194048, second = 2850029568;
    constexpr uint32_t exhausted = 0x8002000c;
    static_assert(ScopedMap::budget == (1536ull << 20) && ScopedMap::extended_budget == (3ull << 30));
    static_assert(ScopedMap::large_budget == (8ull << 30));
    runtime::live_profile::Checkpoints opts;
    if (automatic) opts.apply_automatic_defaults();
    else opts.large_mappings = true;
    ReservedMemory session(opts.large_mappings, opts.extended_mappings, opts.automatic_direct);
    auto& [vm, direct, maps] = session;
    Archive archive;
    try {
        maps.checkpoint(archive);
        check(false);
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "checkpoint_large_mappings");
    }

    engine.map(slot, page, 6);
    auto& memory = engine.memory();
    auto reserved = [&](auto start, auto size) { return vm.contains(start, size); };
    auto allocated = [&](auto start, auto size) { return direct.contains(start, size); };
    for (bool extended : {false, true}) {
        ScopedMap limited(extended);
        const auto cap = extended ? ScopedMap::extended_budget : ScopedMap::budget;
        const auto generation = limited.generation();
        // An invalid slot is checked only after the budget gate.
        check(limited.map(engine, {.rsi=cap, .rdx=3, .rcx=0x10}, reserved, allocated) == 0x8002000e);
        check(limited.map(engine, {.rsi=cap + page, .rdx=3, .rcx=0x10}, reserved, allocated) == exhausted);
        check(limited.generation() == generation && !limited.mapped_bytes() && limited.query_mappings().empty());
    }
    auto install = [&](uint64_t size) {
        const auto offset = maps.mapped_bytes();
        const auto address = ScopedVm::base + offset;
        engine.write(slot, std::bit_cast<std::array<uint8_t, 8>>(address));
        check(!vm.reserve(memory, slot, size, 0x400090, align));
        check(!direct.allocate_range(memory, {.rsi=ScopedDirect::capacity, .rdx=size,
                                              .rcx=align, .r8=11, .r9=slot + 8}));
        std::array<uint8_t, 8> bytes{};
        check(memory.read(slot + 8, bytes) == cpu::CopyResult::ok && std::bit_cast<uint64_t>(bytes) == offset);
        cpu::Registers r{.rdi=slot, .rsi=size, .rdx=0xf3, .rcx=0x400010, .r8=offset, .r9=align};
        if (offset == first) {
            auto invalid = r;
            invalid.r8 = ScopedDirect::capacity;
            const auto generation = maps.generation();
            check(maps.map(engine, invalid, reserved, allocated) == exhausted);
            check(maps.generation() == generation && maps.mapped_bytes() == first);
            check(maps.query_mappings().size() == 1 && !engine.gpu_readable(address, 1));
        }
        if (offset == first + second) {
            // Above 3 GiB, isolate each overlap with real, distinct owners.
            const auto generation = maps.generation();
            cpu::Registers alias{.rdi=slot, .rsi=page, .rdx=3, .rcx=0x10};
            check(maps.map(engine, alias, reserved, allocated) == exhausted);
            check(!engine.gpu_readable(address, 1));
            engine.write(slot, std::bit_cast<std::array<uint8_t, 8>>(ScopedVm::base));
            alias.r8 = offset;
            check(maps.map(engine, alias, reserved, allocated) == exhausted);
            check(maps.generation() == generation && maps.query_mappings().size() == 2);
            check(maps.mapped_bytes() == offset);
            std::array<uint8_t, 1> edge{};
            check(memory.read(ScopedVm::base, edge) == cpu::CopyResult::ok && edge[0] == 42);
            engine.write(slot, std::bit_cast<std::array<uint8_t, 8>>(address));
        }
        check(!maps.map(engine, r, reserved, allocated));
        check(maps.mapped_bytes() == offset + size && engine.gpu_writable(address, size));
        check(maps.map(engine, r, reserved, allocated) == exhausted);
        // Touch only the two edges, including offsets beyond signed 32 bits.
        for (auto at : {address, address + size - 1}) {
            std::array<uint8_t, 1> value{1};
            check(memory.read(at, value) == cpu::CopyResult::ok && value[0] == 0);
            value[0] = 42;
            check(memory.write(at, value) == cpu::CopyResult::ok);
            check(memory.read(at, value) == cpu::CopyResult::ok && value[0] == 42);
        }
    };
    install(first);
    install(second);
    check(maps.mapped_bytes() == 4106223616ull);
    // One pooled page is available above the extended profile threshold.
    const auto pool = ScopedMap::large_budget;
    check(!direct.allocate_range(memory, {.rdi=pool, .rsi=pool + page, .rdx=page,
                                          .rcx=page, .r9=slot + 8}, true));
    const auto base = ScopedVm::base + pool + page;
    constexpr auto attrs = 12 | (0xf2ull << 32);
    ScopedPrt prt(maps, direct);
    check(!prt.stage({25, base, 2*page}, base, 2*page));
    check(!prt.stage({26, base, page, attrs, 1019}, base, 2*page));
    prt.commit(engine, maps);
    check(maps.mapped_bytes() == first + second + page && engine.gpu_writable(base, page));
    check(maps.query_mappings().back().physical == pool);
    const auto before = maps.generation();
    ScopedPrt empty(maps, direct);
    check(empty.stage({26, base+page, page, attrs, 1019}, base, 2*page) == exhausted);
    check(maps.generation() == before && maps.mapped_bytes() == first + second + page);
    check(!engine.gpu_writable(base+page, page) && maps.sparse_ranges().size() == 1);
    ScopedPrt release(maps, direct);
    check(!release.stage({28, base, page}, base, 2*page));
    release.commit(engine, maps);
    check(maps.mapped_bytes() == first + second && !engine.gpu_writable(base, page));
    check(maps.sparse_ranges().size() == 1 && maps.sparse_ranges().front().size == 2*page);
    install(ScopedMap::large_budget - first - second);
    check(maps.mapped_bytes() == ScopedMap::large_budget);
    const auto generation = maps.generation();
    ScopedPrt full(maps, direct);
    check(full.stage({26, base, page, attrs, 1019}, base, 2*page) == exhausted);
    check(!engine.gpu_writable(base, page) && maps.sparse_ranges().front().size == 2*page);
    auto unexpected = [](auto, auto) -> bool { throw std::logic_error("budget not checked"); };
    check(maps.map(engine, {.rdi=slot, .rsi=page, .rdx=3, .rcx=0x10}, unexpected, unexpected) == exhausted);
    check(maps.generation() == generation && maps.mapped_bytes() == ScopedMap::large_budget);
    check(maps.query_mappings().size() == 3 && !engine.began_execution());
    const auto end = ScopedVm::base + ScopedMap::large_budget;
    check(!engine.gpu_readable(end, 1));
    std::array<uint8_t, 1> byte{};
    check(memory.read(end, byte) == cpu::CopyResult::unmapped);
}
}

int main() try {
    options();
    for (bool automatic : {true, false}) {
        sparse_maps(*cpu::unicorn(), automatic);
        if (cpu::fexcore_primary_available()) sparse_maps(*cpu::fexcore(), automatic);
    }
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
