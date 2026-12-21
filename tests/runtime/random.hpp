#pragma once
#include "services/random.hpp"

#include <array>
#include <stdexcept>

inline void test_guest_rand() {
    using namespace ps5;
    constexpr uint64_t trap = 0x70000000;
    loader::Binding b{};
    b.symbol = "cpCOXWMgha0#A#B";
    b.type = 7;
    b.value = trap;
    b.decision = loader::BindingDecision::bound;
    b.required = {"libc.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    if (!services::rand_binding(b, trap) || services::rand_binding(b, trap + 1))
        throw std::runtime_error("wrong guest rand trap");
    b.symbol = b.required.identifier = b.selected->identity.identifier = "VPbJwTCgME0#A#B";
    if (services::rand_binding(b, trap)) throw std::runtime_error("srand accepted as rand");

    if (!services::srand_binding(b, trap) || services::srand_binding(b, trap + 1))
        throw std::runtime_error("wrong guest srand trap");
    services::Random seeded;
    seeded.seed(120);
    if (seeded.next() != 644511035) throw std::runtime_error("wrong seeded guest rand");
    seeded.seed(0);
    if (seeded.next() != 0) throw std::runtime_error("wrong zero seed");

    // First six outputs from the default seed. Start another session midway.
    constexpr std::array<uint64_t, 6> expected{
        408024109, 11635919, 196474438, 117649705, 812669700, 553475508};
    services::Random first;
    for (size_t i = 0; i < 3; ++i)
        if (first.next() != expected[i]) throw std::runtime_error("wrong guest rand sequence");
    services::Random second;
    for (auto value : expected)
        if (second.next() != value) throw std::runtime_error("wrong guest rand restart");
    for (size_t i = 3; i < expected.size(); ++i)
        if (first.next() != expected[i]) throw std::runtime_error("shared guest rand state");
}
