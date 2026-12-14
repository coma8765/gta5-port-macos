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
        throw std::runtime_error("driver attempted write");
    }
};

void binding(std::string symbol, auto accept, auto other) {
    constexpr uint64_t trap = 0x4000;
    loader::Binding b;
    b.symbol = symbol;
    b.type = 7;
    b.value = trap;
    b.required = {"libSceAgcDriver.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    b.decision = loader::BindingDecision::bound;
    require(accept(b, trap) && !other(b, trap) && !registration_query_binding(b, trap), "wrong driver call");
    require(!accept(b, trap + 1), "wrong trap");
    b.deferred = true;
    require(!accept(b, trap), "deferred driver call");
    b.deferred = false;
    b.required.module = "libSceAgc.prx";
    require(!accept(b, trap), "wrong module");
    b.required = b.selected->identity;
    b.selected->identity.version = "257/2";
    require(!accept(b, trap), "wrong version");
    b.selected->identity = b.required;
    b.required.kind = loader::SymbolKind::data;
    require(!accept(b, trap), "data binding");
}

void outputs(auto call, std::string_view reason) {
    Memory memory;
    memory.bytes.fill(0xa5);
    memory.bytes[16] = 7;
    const auto before = memory.bytes;
    require(call(memory, 16) == 0x8a6c9018u && call(memory, 8) == 0x8a6c9018u,
            "wrong unavailable status");
    auto reject = [&](uint64_t output) {
        try {
            call(memory, output);
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) == reason) return;
            throw;
        }
        throw std::runtime_error("accepted invalid driver output");
    };
    for (auto bad : std::array<uint64_t, 4>{0, 9, 20, UINT64_MAX - 3}) reject(bad);
    memory.readable = false;
    reject(16);
    require(memory.bytes == before, "driver query changed guest memory");
}
}

int main() {
    binding("F0ZXt5q0ZTA#A#B", default_owner_binding, max_name_length_binding);
    binding("uJziRsODk1c#A#B", max_name_length_binding, default_owner_binding);
    binding("X-Nm5KLREeg#A#B", register_owner_binding, default_owner_binding);
    outputs(register_owner, "invalid_register_owner_output");
    outputs(default_owner, "invalid_default_owner_output");
    outputs(max_name_length, "invalid_max_name_length_output");
}
