#include "services/system_status.hpp"

#include <algorithm>
#include <string_view>

using namespace ps5;
using namespace ps5::services;

namespace {
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 144> bytes{};
    size_t writable{144};
    unsigned writes{};

    cpu::CopyResult read(uint64_t, std::span<uint8_t>) override {
        throw std::runtime_error("unexpected status read");
    }

    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> input) override {
        ++writes;
        if (address > bytes.size() || input.size() > bytes.size() - address)
            return cpu::CopyResult::unmapped;
        if (address + input.size() > writable) return cpu::CopyResult::protected_access;
        std::copy(input.begin(), input.end(), bytes.data() + address);
        return cpu::CopyResult::ok;
    }
};

void binding(std::string symbol, auto match, auto other) {
    constexpr uint64_t trap = 0x4000;
    loader::Binding b;
    b.symbol = symbol;
    b.type = 7;
    b.value = trap;
    b.required = {"libSceSystemService.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    b.decision = loader::BindingDecision::bound;
    require(match(b, trap) && !other(b, trap), "system service identity");
    require(!match(b, trap + 1), "wrong trap");
    b.deferred = true;
    require(!match(b, trap), "deferred system service");
    b.deferred = false;
    b.selected->identity.version = "257/2";
    require(!match(b, trap), "wrong provider version");
    b.selected->identity = b.required;
    b.required.module = b.selected->identity.module = "libSceUserService.prx";
    require(!match(b, trap), "wrong module");
}
}

int main() {
    binding("rPo6tV8D9bM#A#B", system_status_binding, hide_splash_binding);
    binding("Vo5V8KAwCmk#A#B", hide_splash_binding, system_status_binding);

    SystemStatus session, other;
    binding("fZo48un7LK4#A#B", system_param_binding, system_status_binding);
    Memory locale;
    locale.bytes.fill(0x55);
    auto expected_locale = locale.bytes;
    std::fill_n(expected_locale.begin() + 140, 4, 0);
    expected_locale[140] = 1;
    require(!session.language(locale, 1, 140) && locale.bytes == expected_locale, "language extent");
    locale.writable = 143;
    for (auto [id, output] : {std::pair{2, 4}, {1, 0}, {1, 5}, {1, 140}}) {
        try {
            session.language(locale, id, output);
        } catch (const std::runtime_error&) {
            require(locale.bytes == expected_locale, "language write on error");
            continue;
        }
        throw std::runtime_error("accepted invalid language query");
    }
    Memory m;
    auto check = [&](uint8_t sentinel) {
        m.bytes.fill(sentinel);
        auto expected = m.bytes;
        std::fill_n(expected.begin() + 4, 136, 0);
        require(session.get(m, 4) == 0 && m.bytes == expected, "status extent or bytes");
    };
    check(0xa1);
    require(!session.splash_hidden(), "status query hid splash");
    require(session.hide_splash() == 0 && session.splash_hidden(), "splash release");
    require(session.hide_splash() == 0 && session.splash_hidden(), "repeated release");
    check(0x5a);
    require(m.writes == 2 && !other.splash_hidden(), "write count or session leak");

    m.bytes.fill(0xcd);
    const auto before = m.bytes;
    auto reject = [&](uint64_t address) {
        try {
            session.get(m, address);
        } catch (const std::runtime_error& e) {
            require(std::string_view(e.what()) == "system_status_unwritable", "unexpected error");
            require(m.bytes == before && session.splash_hidden(), "partial status change");
            return;
        }
        throw std::runtime_error("invalid status pointer accepted");
    };
    for (auto address : std::array<uint64_t, 4>{0, 5, 12, UINT64_MAX - 3}) reject(address);
    m.writable = 139;
    reject(4);
}
