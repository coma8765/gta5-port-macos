#include "services/threads.hpp"

#include <algorithm>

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
        if (error.what() == reason) return;
        throw;
    }
    throw std::runtime_error("unexpected thread service success");
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 96> bytes{};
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

void bindings() {
    constexpr std::array ids{"nsYoNRywwNg#C#D", "UTXzJbWhhTE#C#D", "62KCwEMmzcM#C#D", "6UgtwV+0zb4#C#D"};
    constexpr std::array check{thread_attr_init_binding, thread_attr_stack_binding,
                               thread_attr_destroy_binding, thread_create_binding};
    constexpr uint64_t trap = 0x4000;
    for (size_t i = 0; i < ids.size(); ++i) {
        loader::Binding b;
        b.symbol = ids[i];
        b.type = 7;
        b.value = trap;
        b.required = {"libkernel.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
        b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
        b.decision = loader::BindingDecision::bound;
        for (size_t j = 0; j < ids.size(); ++j)
            require(check[j](b, trap) == (i == j), "wrong thread call");
        require(!check[i](b, trap + 1), "wrong trap");
        b.required.module = "libc.prx";
        require(!check[i](b, trap), "wrong module");
        b.required = b.selected->identity;
        b.selected->identity.version = "257/2";
        require(!check[i](b, trap), "wrong provider version");
        b.selected->identity = b.required;
        b.deferred = true;
        require(!check[i](b, trap), "deferred call");
    }
}
}

int main() {
    bindings();
    Threads session, other;
    Memory memory;
    memory.bytes.fill(0xa5);
    constexpr uint64_t slot = 8, size = 262144;
    auto stack = [&] { session.attr_stack(memory, slot, size); };
    auto destroy = [&] { session.attr_destroy(memory, slot); };
    auto create = [&](uint64_t out = 24, uint64_t entry = 4096, uint64_t arg = 0, uint64_t name = 64) {
        return session.create(memory, out, slot, entry, arg, name);
    };
    rejects("invalid_thread_attribute", stack);
    rejects("invalid_thread_attribute", destroy);
    const auto untouched = memory.bytes;
    for (auto bad : std::array<uint64_t, 3>{0, 89, UINT64_MAX})
        rejects("thread_attribute_unwritable", [&] { session.attr_init(memory, bad); });
    require(memory.bytes == untouched && !session.stack_size(), "partial init");
    auto expected = untouched;
    std::fill_n(expected.begin() + slot, 8, 0);
    expected[slot] = 1;
    require(!session.attr_init(memory, slot) && memory.bytes == expected, "attribute extent");
    rejects("thread_attribute_limit", [&] { session.attr_init(memory, slot); });
    rejects("invalid_thread_attribute", [&] { other.attr_stack(memory, slot, size); });
    rejects("unsupported_thread_configuration", create);
    rejects("unsupported_thread_stack_size", [&] { session.attr_stack(memory, slot, UINT64_MAX); });
    require(!session.stack_size(), "unrequested stack");
    require(!session.attr_stack(memory, slot, size) && session.stack_size() == size, "stack request");
    memory.bytes[slot] = 2;
    rejects("invalid_thread_attribute", destroy);
    memory.bytes[slot] = 1;
    memory.writable = false;
    rejects("thread_attribute_unwritable", destroy);
    memory.writable = true;
    require(memory.bytes == expected && session.stack_size() == size, "failed destroy changed state");

    const auto writes = memory.writes;
    for (auto bad : std::array<uint64_t, 4>{0, slot + 7, 89, UINT64_MAX})
        rejects("invalid_thread_output", [&] { create(bad); });
    rejects("unsupported_thread_configuration", [&] { create(24, 0); });
    rejects("unsupported_thread_configuration", [&] { create(24, 4096, 1); });
    rejects("unsupported_thread_configuration", [&] { create(24, 4096, 0, 0); });
    rejects("thread_name_unreadable", [&] { create(24, 4096, 0, 95); });
    rejects("thread_name_unterminated", create);
    memory.bytes.back() = expected.back() = 0;
    require(create() == 0x80020023u && create() == 0x80020023u, "single-thread capacity");
    require(memory.writes == writes && memory.bytes == expected && session.stack_size() == size,
            "unavailable create changed guest state");

    expected[slot] = 0;
    require(!session.attr_destroy(memory, slot) && !session.stack_size() && memory.bytes == expected,
            "destroy did not clear slot");
    rejects("invalid_thread_attribute", destroy);
    require(!session.attr_init(memory, slot) && memory.bytes[slot] == 2, "reused stale token");
    memory.bytes[slot] = 1;
    rejects("invalid_thread_attribute", stack);
    session = Threads{};
    rejects("invalid_thread_attribute", stack);
}
