#include "services/pad.hpp"

#include <array>

using namespace ps5;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("pad check failed");
}

void rejects(std::string_view reason, auto action) {
    try {
        action();
    } catch (const std::runtime_error& error) {
        check(error.what() == reason);
        return;
    }
    throw std::runtime_error("expected pad diagnostic");
}

void binding_checks(std::string symbol, bool (*matches)(const loader::Binding&, uint64_t)) {
    constexpr uint64_t trap = 0x12000;
    loader::Binding b;
    b.type = 7;
    b.symbol = symbol;
    b.required = {"libScePad.prx", 0x209, "257/1", loader::SymbolKind::function, symbol};
    b.decision = loader::BindingDecision::bound;
    b.value = trap;
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    check(matches(b, trap));
    check(!matches(b, trap + 1));
    auto invalid = [&](auto edit) {
        auto copy = b;
        edit(copy);
        check(!matches(copy, copy.value));
    };
    invalid([](auto& c) { c.value = c.selected->address = 0; });
    invalid([](auto& c) { c.value = c.selected->address = UINT64_MAX; });
    invalid([](auto& c) { c.selected->identity.module = "other.prx"; });
    invalid([](auto& c) { c.selected->identity.version = "257/2"; });
    invalid([](auto& c) { c.required.abi = 0x208; });
    invalid([](auto& c) { c.required.kind = loader::SymbolKind::data; });
    invalid([](auto& c) { c.selected->source = loader::ProviderSource::guest; });
    invalid([](auto& c) { c.deferred = true; });
    invalid([](auto& c) {
        c.symbol = c.required.identifier = c.selected->identity.identifier = "AAAAAAAAAAA#M#N";
    });
}
}

int main() {
    binding_checks("hv1luiJrqQM#M#N", services::pad_init_binding);
    binding_checks("xk0AcarP3V4#M#N", services::pad_open_binding);
    services::Pad pad, other;
    rejects("pad_not_initialized", [&] { pad.open(1, 0, 0, 0); });
    check(!pad.initialized());
    check(pad.initialize() == 0 && pad.initialized());
    rejects("pad_already_initialized", [&] { pad.initialize(); });
    check(pad.initialized() && !other.initialized());
    check(other.initialize() == 0);
    for (auto args : {std::array<uint64_t, 4>{0, 0, 0, 0}, {2, 0, 0, 0},
                      {1, 1, 0, 0}, {1, 0, 1, 0}, {1, 0, 0, UINT64_MAX}}) {
        rejects("unsupported_pad_configuration", [&] {
            pad.open(args[0], args[1], args[2], args[3]);
        });
        check(!pad.connected(1));
    }
    check(pad.open(1, 0, 0, 0) == 1);
    rejects("pad_already_open", [&] { pad.open(1, 0, 0, 0); });
    check(pad.connected(1) && !other.connected(1));
    check(!pad.connected(0) && !pad.connected(2) && !pad.connected(0x100000001));
    check(other.open(1, 0, 0, 0) == 1);
}
