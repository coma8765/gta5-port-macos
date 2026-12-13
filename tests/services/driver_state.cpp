#include "services/driver_state.hpp"

#include <algorithm>

using namespace ps5;
using namespace ps5::services;

namespace {
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 20> bytes{};
    bool readable{true};

    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (!readable) return cpu::CopyResult::protected_access;
        if (address > bytes.size() || out.size() > bytes.size() - address)
            return cpu::CopyResult::unmapped;
        std::copy_n(bytes.data() + address, out.size(), out.data());
        return cpu::CopyResult::ok;
    }

    cpu::CopyResult write(uint64_t, std::span<const uint8_t>) override {
        throw std::runtime_error("default owner attempted write");
    }
};

void binding() {
    constexpr uint64_t trap = 0x4000;
    loader::Binding b;
    b.symbol = "F0ZXt5q0ZTA#A#B";
    b.type = 7;
    b.value = trap;
    b.required = {"libSceAgcDriver.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    b.decision = loader::BindingDecision::bound;
    require(default_owner_binding(b, trap) && !registration_query_binding(b, trap), "wrong owner call");
    require(!default_owner_binding(b, trap + 1), "wrong trap");
    b.deferred = true;
    require(!default_owner_binding(b, trap), "deferred owner call");
    b.deferred = false;
    b.required.module = "libSceAgc.prx";
    require(!default_owner_binding(b, trap), "wrong module");
    b.required = b.selected->identity;
    b.selected->identity.version = "257/2";
    require(!default_owner_binding(b, trap), "wrong version");
    b.selected->identity = b.required;
    b.required.kind = loader::SymbolKind::data;
    require(!default_owner_binding(b, trap), "data binding");
}
}

int main() {
    binding();
    Memory memory;
    memory.bytes.fill(0xa5);
    memory.bytes[16] = 7;
    const auto before = memory.bytes;
    require(default_owner(memory, 16) == 0x8a6c9018u && default_owner(memory, 8) == 0x8a6c9018u,
            "wrong unavailable status");
    auto reject = [&](uint64_t output) {
        try {
            default_owner(memory, output);
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) == "invalid_default_owner_output") return;
            throw;
        }
        throw std::runtime_error("accepted invalid owner output");
    };
    for (auto bad : std::array<uint64_t, 4>{0, 9, 20, UINT64_MAX - 3}) reject(bad);
    memory.readable = false;
    reject(16);
    require(memory.bytes == before, "owner query changed guest memory");
}
