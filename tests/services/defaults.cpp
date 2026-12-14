#include "services/defaults.hpp"

using namespace ps5;
using namespace ps5::services;

namespace {
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void rejects(std::string_view reason, auto call) {
    try {
        call();
    } catch (const std::runtime_error& error) {
        if (reason == error.what()) return;
        throw;
    }
    throw std::runtime_error("unexpected defaults success");
}

void binding(std::string symbol, auto accept, auto other) {
    constexpr uint64_t trap = 0x4000;
    loader::Binding b;
    b.symbol = symbol;
    b.type = 7;
    b.value = trap;
    b.required = {"libSceAgc.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    b.decision = loader::BindingDecision::bound;
    require(accept(b, trap) && !other(b, trap) && !accept(b, trap + 1), "defaults identity");
    b.deferred = true;
    require(!accept(b, trap), "deferred call");
    b.deferred = false;
    b.required.module = "libSceAgcDriver.prx";
    require(!accept(b, trap), "wrong module");
    b.required = b.selected->identity;
    b.selected->identity.version = "257/2";
    require(!accept(b, trap), "wrong provider version");
}

template<class T>
T read(cpu::GuestMemory& memory, uint64_t address) {
    std::array<uint8_t, sizeof(T)> bytes{};
    require(memory.read(address, bytes) == cpu::CopyResult::ok, "unreadable defaults");
    return std::bit_cast<T>(bytes);
}

void inspect(cpu::Engine& engine, bool internal, const auto& records,
             std::array<uint32_t, 4> counts, std::array<unsigned, 4> lengths) {
    auto& memory = engine.memory();
    const auto base = Defaults::get(engine, 13, internal);
    require(base == (internal ? 0x51200000 : 0x51000000), "defaults base");
    auto readonly = [&](uint64_t address) {
        require(address >= base && address < base + 0x200000 &&
                memory.write(address, std::array<uint8_t, 1>{0xff}) == cpu::CopyResult::protected_access,
                "defaults mapping");
    };
    readonly(base);
    const auto entries = read<uint64_t>(memory, base + 48);
    readonly(entries);
    require(read<uint64_t>(memory, base + 56) == records.size(), "defaults count or padding");
    size_t index = 0;
    for (size_t bank = 0; bank < 4; ++bank) {
        const auto table = read<uint64_t>(memory, base + 8 * bank);
        require(read<uint32_t>(memory, base + 32 + 4 * bank) == counts[bank], "aggregate count");
        require((table != 0) == (lengths[bank] != 0), "empty bank");
        if (table) readonly(table);
        for (size_t slot = 0; slot < lengths[bank]; ++slot, ++index) {
            const auto& r = records.at(index);
            auto record = read<std::array<uint32_t, 3>>(memory, entries + 12 * index);
            require(record == std::array<uint32_t, 3>{r.key, r.location, 0}, "register record");
            const auto data = read<uint64_t>(memory, table + 8 * slot);
            readonly(data);
            for (size_t i = 0; i < r.known; ++i) {
                const auto& pair = agc_measured::pairs.at(r.first + i);
                require(read<uint32_t>(memory, data + 8 * i) == pair.offset &&
                        read<uint32_t>(memory, data + 8 * i + 4) == pair.value, "register pair");
            }
            if (r.known < r.requested || slot + 1 == lengths[bank]) {
                auto end = data + 8 * r.known;
                if (internal && r.key == 0x929fd95d) {
                    require(read<uint64_t>(memory, end) == 0x262, "modeled GE_USER_VGPR_EN");
                    end += 8;
                }
                std::array<uint8_t, 8> bytes{};
                require(end % 0x4000 == 0 && memory.read(end - 4, bytes) == cpu::CopyResult::unmapped,
                        "defaults prefix ends inside mapped memory");
                for (size_t offset = 0; offset < 0x4000; offset += 4096)
                    require(memory.read(end + offset, bytes) == cpu::CopyResult::unmapped, "missing guard");
            }
        }
    }
    require(index == records.size() && Defaults::get(engine, 13, internal) == base, "unstable table");
}

}

int main() {
    binding("2JtWUUiYBXs#B#C", agc_defaults_binding, agc_internal_binding);
    binding("wRbq6ZjNop4#B#C", agc_internal_binding, agc_defaults_binding);
    auto engine = cpu::unicorn();
    rejects("invalid_agc_defaults", [&] { Defaults::get(*engine, 13, false); });
    Defaults::map(*engine);
    for (bool internal : {false, true})
        rejects("unsupported_agc_version", [&] { Defaults::get(*engine, 12, internal); });
    inspect(*engine, false, agc_measured::public_records, {488, 162, 56, 0}, {84, 32, 21, 0});
    inspect(*engine, true, agc_measured::internal_records, {8, 12, 1, 6}, {8, 12, 1, 3});
    require(!engine->began_execution(), "defaults ran guest code");

    // Privileged corruption must be detected before handing out a descriptor.
    engine->write(Defaults::public_base + 56, std::array<uint8_t, 1>{0});
    rejects("invalid_agc_defaults", [&] { Defaults::get(*engine, 13, false); });
    require(Defaults::get(*engine, 13, true) == Defaults::internal_base, "shared defaults backing");
    auto id = engine->create({.rip = Defaults::internal_base});
    const auto exit = engine->run(id, 1, std::chrono::steady_clock::now() + std::chrono::seconds(1));
    require(exit.reason == cpu::Reason::fault && exit.detail == "execute_protected", "executable descriptor");

    auto collision = cpu::unicorn();
    collision->map(Defaults::public_base + 3 * 0x4000, 4096, 6);
    rejects("agc_defaults_guard_collision", [&] { Defaults::map(*collision); });
}
