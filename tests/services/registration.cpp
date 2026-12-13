#include "services/registration.hpp"

#include <algorithm>

using namespace ps5;
using namespace ps5::services;

namespace {
void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 28> bytes{};
    bool writable{true};
    unsigned writes{};

    cpu::CopyResult read(uint64_t, std::span<uint8_t>) override {
        throw std::runtime_error("unexpected query read");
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

void binding() {
    constexpr uint64_t trap = 0x4000;
    loader::Binding b;
    b.symbol = "AOLcoIkQDgM#A#B";
    b.type = 7;
    b.value = trap;
    b.required = {"libSceAgcDriver.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    b.decision = loader::BindingDecision::bound;
    require(registration_query_binding(b, trap) && !registration_query_binding(b, trap + 1), "query trap");
    b.deferred = true;
    require(!registration_query_binding(b, trap), "deferred query");
    b.deferred = false;
    b.required.module = "libSceAgc.prx";
    require(!registration_query_binding(b, trap), "wrong module");
    b.required = b.selected->identity;
    b.selected->identity.version = "257/2";
    require(!registration_query_binding(b, trap), "wrong version");
    b.selected->identity = b.required;
    b.required.kind = loader::SymbolKind::data;
    require(!registration_query_binding(b, trap), "data binding");
}
}

int main() {
    binding();
    Memory memory;
    memory.bytes.fill(0xa5);
    const auto before = memory.bytes;
    auto reject = [&](uint64_t address, uint64_t rsi, uint64_t rdx, std::string_view reason) {
        try {
            registration_query(memory, address, rsi, rdx);
        } catch (const std::runtime_error& error) {
            if (reason != error.what()) throw;
            require(memory.bytes == before, "partial registration output");
            return;
        }
        throw std::runtime_error("accepted invalid registration query");
    };
    reject(8, 127, 64, "unsupported_registration_query");
    reject(8, 128, 65, "unsupported_registration_query");
    reject(8, 0x100000080ull, 64, "unsupported_registration_query");
    require(!memory.writes, "invalid configuration touched output");
    for (auto bad : std::array<uint64_t, 4>{0, 9, 24, UINT64_MAX - 7})
        reject(bad, 128, 64, "registration_output_unwritable");
    memory.writable = false;
    reject(8, 128, 64, "registration_output_unwritable");
    memory.writable = true;
    memory.writes = 0;
    auto expected = before;
    std::fill_n(expected.begin() + 8, 8, 0);
    require(registration_query(memory, 8, 128, 64) == 0x8a6c9018u &&
            memory.writes == 1 && memory.bytes == expected, "wrong registration result or extent");
}
