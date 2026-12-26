#include "scoped_live.hpp"
#include "services/scoped_map.hpp"
#include "services/scoped_vm.hpp"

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
    check(!parse({}, true).large_mappings);
    check(parse({extended, "--checkpoint-load", "previous"}, true).extended_mappings);
    check(parse({large, "--unicorn"}, true).large_mappings);
    check(parse({"--experimental-fexcore", large, "--validate-runtime"}, true).large_mappings);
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

void sparse_maps(cpu::Engine& engine) {
    using namespace services;
    constexpr uint64_t page = ScopedDirect::page, slot = 0x100000, align = 65536;
    constexpr uint64_t first = 1256194048, second = 2850029568;
    constexpr uint32_t exhausted = 0x8002000c;
    static_assert(ScopedMap::budget == (1536ull << 20) && ScopedMap::extended_budget == (3ull << 30));
    static_assert(ScopedMap::large_budget == (8ull << 30));
    auto maps = ScopedMap::large();
    Archive archive;
    try {
        maps.checkpoint(archive);
        check(false);
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "checkpoint_large_mappings");
    }

    ScopedVm vm;
    auto direct = ScopedDirect::large();
    engine.map(slot, page, 6);
    auto& memory = engine.memory();
    auto reserved = [&](auto start, auto size) { return vm.contains(start, size); };
    auto allocated = [&](auto start, auto size) { return direct.contains(start, size); };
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
    install(ScopedMap::large_budget - first - second);
    check(maps.mapped_bytes() == ScopedMap::large_budget);
    auto unexpected = [](auto, auto) -> bool { throw std::logic_error("budget not checked"); };
    check(maps.map(engine, {.rdi=slot, .rsi=page, .rdx=3, .rcx=0x10}, unexpected, unexpected) == exhausted);
    check(maps.query_mappings().size() == 3 && !engine.began_execution());
    const auto end = ScopedVm::base + ScopedMap::large_budget;
    check(!engine.gpu_readable(end, 1));
    std::array<uint8_t, 1> byte{};
    check(memory.read(end, byte) == cpu::CopyResult::unmapped);
}
}

int main() try {
    options();
    sparse_maps(*cpu::unicorn());
    if (cpu::fexcore_primary_available()) sparse_maps(*cpu::fexcore());
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
