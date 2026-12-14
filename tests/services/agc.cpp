#include "services/agc.hpp"
#include "runtime/agc_queue.hpp"

#include <algorithm>

using namespace ps5;
using namespace ps5::services;

namespace {
void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

void rejects(std::string_view reason, auto call) {
    try {
        call();
    } catch (const std::runtime_error& error) {
        if (reason == error.what()) return;
        throw;
    }
    throw std::runtime_error("unexpected AGC success");
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 64> bytes{};
    bool writable{true};
    unsigned writes{};

    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (address > bytes.size() || out.size() > bytes.size() - address)
            return cpu::CopyResult::unmapped;
        std::copy_n(bytes.data() + address, out.size(), out.data());
        return cpu::CopyResult::ok;
    }

    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> in) override {
        ++writes;
        if (!writable) return cpu::CopyResult::protected_access;
        if (address > bytes.size() || in.size() > bytes.size() - address)
            return cpu::CopyResult::unmapped;
        std::copy(in.begin(), in.end(), bytes.data() + address);
        return cpu::CopyResult::ok;
    }
};

void binding(std::string symbol, auto accept, auto other) {
    constexpr uint64_t trap = 0x4000;
    loader::Binding b;
    b.symbol = symbol;
    b.type = 7;
    b.value = trap;
    b.required = {"libSceAgc.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    b.decision = loader::BindingDecision::bound;
    require(accept(b, trap) && !other(b, trap) && !accept(b, trap + 1), "wrong AGC binding");
    b.deferred = true;
    require(!accept(b, trap), "deferred call");
    b.deferred = false;
    b.required.module = "libSceAgcDriver.prx";
    require(!accept(b, trap), "wrong module");
    b.required = b.selected->identity;
    b.selected->identity.version = "257/2";
    require(!accept(b, trap), "wrong version");
    b.selected->identity = b.required;
    b.required.kind = loader::SymbolKind::data;
    require(!accept(b, trap), "data binding");
}
}

int main() {
    binding("TRO721eVt4g#B#C", runtime::reset_queue_binding, agc_init_binding);
    binding("23LRUSvYu1M#B#C", agc_init_binding, agc_trinity_binding);
    binding("BfBDZGbti7A#B#C", agc_trinity_binding, agc_init_binding);
    Memory memory;
    memory.bytes.fill(0xa5);
    std::fill_n(memory.bytes.begin() + 32, 32, 0);
    memory.bytes[36] = 1;
    auto expected = memory.bytes;
    Agc session, other;
    auto init = [&] { return session.initialize(memory, 32, 13); };
    auto mode = [&] { return session.trinity(memory, 8); };
    rejects("agc_not_initialized", mode);
    for (auto bad : std::array<uint64_t, 3>{0, 33, UINT64_MAX})
        rejects("agc_state_unreadable", [&] { session.initialize(memory, bad, 13); });
    for (auto bad : std::array<uint64_t, 4>{8, 12, 14, 0x10000000dull})
        rejects("unsupported_agc_version", [&] { session.initialize(memory, 32, bad); });
    for (size_t i = 32; i < memory.bytes.size(); ++i) {
        memory.bytes[i] ^= 1;
        rejects("unsupported_agc_state", init);
        memory.bytes[i] ^= 1;
    }
    require(!session.initialized() && !memory.writes, "rejected init changed state");
    require(!init() && session.initialized() && !init() && !memory.writes && memory.bytes == expected,
            "initialization mutated state buffer");
    rejects("agc_not_initialized", [&] { other.trinity(memory, 8); });
    for (auto bad : std::array<uint64_t, 3>{0, 64, UINT64_MAX})
        rejects("agc_mode_unwritable", [&] { session.trinity(memory, bad); });
    memory.writable = false;
    rejects("agc_mode_unwritable", mode);
    require(memory.bytes == expected, "rejected mode query changed bytes");
    memory.writable = true;
    expected[8] = 0;
    require(!mode() && memory.bytes == expected, "wrong mode byte or extent");
    session = Agc{};
    rejects("agc_not_initialized", mode);
}
