#include "services/uds_events.hpp"

#include <algorithm>

using namespace ps5;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("UDS check failed");
}

struct Memory : cpu::GuestMemory {
    std::array<uint8_t, 48> bytes{};
    bool writable{true};

    cpu::CopyResult read(uint64_t address, std::span<uint8_t> data) override {
        if (address > UINT64_MAX - data.size()) return cpu::CopyResult::overflow;
        if (address + data.size() > bytes.size()) return cpu::CopyResult::unmapped;
        std::copy_n(bytes.data() + address, data.size(), data.data());
        return cpu::CopyResult::ok;
    }

    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> data) override {
        if (!writable) return cpu::CopyResult::protected_access;
        if (address > UINT64_MAX - data.size()) return cpu::CopyResult::overflow;
        if (address + data.size() > bytes.size()) return cpu::CopyResult::unmapped;
        std::copy(data.begin(), data.end(), bytes.data() + address);
        return cpu::CopyResult::ok;
    }
};

void bindings() {
    using namespace loader;
    struct Import {
        const char* symbol;
        bool (*matches)(const Binding&, uint64_t);
    };
    constexpr std::array imports{
        Import{"sjaobBgqeB4#A#Z", services::uds_initialize_binding},
        Import{"5zBnau1uIEo#A#Z", services::uds_create_context_binding},
        Import{"hT0IAEvN+M0#A#Z", services::uds_create_handle_binding},
        Import{"tpFJ8LIKvPw#A#Z", services::uds_register_context_binding},
    };
    constexpr uint64_t trap = 0x70000020;
    for (const auto& entry : imports) {
        Binding b{};
        b.type = 7;
        b.value = trap;
        b.symbol = entry.symbol;
        b.decision = BindingDecision::bound;
        b.required = {"libSceNpUniversalDataSystem.prx", 0x209, "257/1", SymbolKind::function, b.symbol};
        b.selected = Provider{b.required, ProviderSource::runtime, trap};
        for (const auto& other : imports) check(other.matches(b, trap) == (&other == &entry));
        check(!entry.matches(b, trap + 1));
        b.selected->identity.module = "libSceSaveData.native.prx";
        check(!entry.matches(b, trap));
        b.selected->identity = b.required;
        b.required.version = "257/2";
        check(!entry.matches(b, trap));
    }
}
}

int main() {
    bindings();
    Memory memory;
    memory.bytes.fill(0xa5);
    std::fill_n(memory.bytes.data() + 8, 16, 0);
    memory.bytes[8] = 16;
    memory.bytes[17] = 0x40;
    auto expected = memory.bytes;
    auto rejects = [&](std::string_view reason, auto invoke) {
        const auto original = memory.bytes;
        try {
            invoke();
        } catch (const std::runtime_error& error) {
            check(error.what() == reason && memory.bytes == original);
            return;
        }
        throw std::runtime_error("missing UDS diagnostic");
    };

    services::Uds uds;
    auto init = [&] { return uds.initialize(memory, 8); };
    auto context = [&] { return uds.create_context(memory, 28, 1, 0, 0); };
    auto handle = [&] { return uds.create_handle(memory, 36); };
    auto link = [&] { return uds.register_context(1, 1, 0); };
    rejects("uds_not_initialized", context);
    rejects("uds_not_initialized", handle);
    rejects("invalid_uds_registration", link);
    rejects("uds_parameters_unreadable", [&] { uds.initialize(memory, 33); });
    for (size_t i = 8; i != 24; ++i) {
        memory.bytes[i] ^= 1;
        rejects("unsupported_uds_parameters", init);
        memory.bytes[i] ^= 1;
    }
    check(!uds.initialized() && init() == 0 && uds.initialized());
    rejects("uds_already_initialized", init);
    rejects("unsupported_uds_context", [&] { uds.create_context(memory, 28, 2, 0, 0); });
    rejects("unsupported_uds_context", [&] { uds.create_context(memory, 28, 1, 1, 0); });
    rejects("unsupported_uds_context", [&] { uds.create_context(memory, 28, 1, 0, 1); });
    rejects("uds_output_unwritable", [&] { uds.create_context(memory, 45, 1, 0, 0); });
    memory.writable = false;
    rejects("uds_output_unwritable", context);
    memory.writable = true;
    check(!uds.context_created() && context() == 0 && uds.context_created());
    std::fill_n(expected.data() + 28, 4, 0);
    expected[28] = 1;
    check(memory.bytes == expected);
    rejects("uds_context_exists", context);
    rejects("invalid_uds_registration", link);
    rejects("uds_output_unwritable", [&] { uds.create_handle(memory, UINT64_MAX); });
    check(!uds.handle_created() && handle() == 0 && uds.handle_created());
    std::fill_n(expected.data() + 36, 4, 0);
    expected[36] = 1;
    check(memory.bytes == expected);
    rejects("uds_handle_exists", handle);
    rejects("invalid_uds_registration", [&] { uds.register_context(0, 1, 0); });
    rejects("invalid_uds_registration", [&] { uds.register_context(1, 0, 0); });
    rejects("invalid_uds_registration", [&] { uds.register_context(1, 1, 1); });
    check(!uds.registered() && link() == 0 && uds.registered());
    rejects("uds_already_registered", link);
    services::Uds other;
    check(!other.initialized() && !other.context_created() && !other.handle_created() && !other.registered());
    rejects("invalid_uds_registration", [&] { other.register_context(1, 1, 0); });
    check(other.initialize(memory, 8) == 0 && !other.registered() && uds.registered());

    services::OfflineUdsEvents events;
    using Op = services::UdsOp;
    memory.bytes.fill(0xa5);
    check(!events.call(uds, memory, Op::stats, {.rdi = 8}));
    check(std::all_of(memory.bytes.begin() + 8, memory.bytes.begin() + 32, [](auto x) { return x == 0; }));
    check(memory.bytes[7] == 0xa5 && memory.bytes[32] == 0xa5);
    check(events.call(uds, memory, Op::stats, {.rdi = 32}) != 0);
    check(!events.call(uds, memory, Op::create, {.rdi = 1, .rdx = 8, .rcx = 16}));
    auto token = [&](size_t address) {
        std::array<uint8_t, 8> data;
        check(memory.read(address, data) == cpu::CopyResult::ok);
        return std::bit_cast<uint64_t>(data);
    };
    const auto event = token(8), object = token(16);
    check(event && object && event != object);
    check(!events.call(uds, memory, Op::integer, {.rdi = object, .rsi = 1}));
    check(!events.call(uds, memory, Op::string, {.rdi = object, .rsi = 1, .rdx = 2}));
    check(!events.call(uds, memory, Op::array, {.rdi = object, .rsi = 1, .rcx = 24}));
    const auto array = token(24);
    check(!events.call(uds, memory, Op::append, {.rdi = array, .rsi = 1}));
    check(events.call(other, memory, Op::post, {.rdi = 1, .rsi = 1, .rdx = event}) != 0);
    check(!events.call(uds, memory, Op::post, {.rdi = 1, .rsi = 1, .rdx = event}));
    check(!events.call(uds, memory, Op::destroy, {.rdi = event}));
    check(events.call(uds, memory, Op::append, {.rdi = array, .rsi = 1}) != 0);
}
