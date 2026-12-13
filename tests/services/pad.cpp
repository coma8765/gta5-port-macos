#include "services/pad.hpp"

#include <algorithm>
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

struct Memory : cpu::GuestMemory {
    std::array<uint8_t, 128> bytes{};
    bool writable{true};

    cpu::CopyResult read(uint64_t, std::span<uint8_t>) override {
        throw std::runtime_error("unexpected read");
    }

    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> source) override {
        if (!writable) return cpu::CopyResult::protected_access;
        if (address > UINT64_MAX - source.size()) return cpu::CopyResult::overflow;
        if (address + source.size() > bytes.size()) return cpu::CopyResult::unmapped;
        std::copy(source.begin(), source.end(), bytes.data() + address);
        return cpu::CopyResult::ok;
    }
};

void output_bounds(Memory& memory, size_t length, auto query) {
    memory.bytes.fill(0xcc);
    auto before = memory.bytes;
    rejects("invalid_pad_handle", [&] { query(2, 1); });
    rejects("pad_output_unwritable", [&] { query(1, 0); });
    rejects("pad_output_unwritable", [&] { query(1, UINT64_MAX); });
    rejects("pad_output_unwritable", [&] { query(1, memory.bytes.size() - length + 1); });
    memory.writable = false;
    rejects("pad_output_unwritable", [&] { query(1, 1); });
    memory.writable = true;
    check(memory.bytes == before);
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
    binding_checks("gjP9-KQzoUk#M#N", services::pad_controller_information_binding);
    services::Pad pad, other;
    Memory memory;
    auto information = [&](uint64_t handle, uint64_t address) {
        return pad.controller_information(memory, handle, address);
    };
    rejects("invalid_pad_handle", [&] { information(1, 1); });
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
    output_bounds(memory, 28, information);
    check(information(1, 4) == 0);
    constexpr std::array<uint8_t, 28> expected_info{
        0xa4, 0x70, 0x33, 0x42, 0x80, 7, 0x38, 4, 13, 13, 0, 1, 1};
    check(memory.bytes[3] == 0xcc && memory.bytes[32] == 0xcc);
    check(std::equal(expected_info.begin(), expected_info.end(), memory.bytes.begin() + 4));
}
