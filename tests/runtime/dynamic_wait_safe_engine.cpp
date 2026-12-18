#include "runtime/agc_wait_safe.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>
#include <string_view>

using namespace ps5;
using namespace ps5::runtime;

namespace {
constexpr uint64_t page = 16 * 1024;
constexpr uint64_t dcb = 0x123400010000ull;
constexpr uint64_t buffer = 0x200000;

void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

template<class T>
void put(cpu::Engine& engine, uint64_t address, const T& value) {
    engine.write(address, std::bit_cast<std::array<uint8_t, sizeof(T)>>(value));
}

template<class T>
T get(cpu::Engine& engine, uint64_t address) {
    std::array<uint8_t, sizeof(T)> bytes{};
    require(engine.memory().read(address, bytes) == cpu::CopyResult::ok, "readback failed");
    return std::bit_cast<T>(bytes);
}

void reject_exact(auto&& action, std::string_view expected, const char* message) {
    try {
        action();
    } catch (const std::runtime_error& error) {
        require(error.what() == expected, message);
        return;
    }
    throw std::runtime_error(message);
}

using Descriptor = std::array<uint64_t, 7>;
using Packet = std::array<uint32_t, 4>;

void set_dcb(cpu::Engine& engine, uint64_t up, uint64_t down = buffer + page) {
    put(engine, dcb, Descriptor{buffer, buffer + page, up, down, 0, 0, 0});
}

void test_packets_and_port_validation() {
    auto backend = cpu::unicorn();
    auto& engine = *backend;
    engine.map(dcb, page, 6);
    engine.map(buffer, page, 6);
    engine.protect_data(buffer, page, 6);
    set_dcb(engine, buffer + 0x40);
    services::VideoOut video;
    require(video.open(255, 0, 0, 0) == 1, "video port registration");

    const cpu::Registers args{.rdi = dcb,
                              .rsi = 0x100000001ull,
                              .rdx = 0xabcdef01deadbeefull};
    require(agc_wait_safe(engine, args, video) == buffer + 0x40, "wait-safe cursor");
    require(get<Packet>(engine, buffer + 0x40) ==
                Packet{0xc0021018, 1, 0xdeadbeef, 0},
            "wait-safe packet or register-width encoding");
    require(get<uint64_t>(engine, dcb + 16) == buffer + 0x50,
            "wait-safe cursor publication");

    const auto before_dcb = get<Descriptor>(engine, dcb);
    const auto before_packet = get<Packet>(engine, buffer + 0x40);
    const cpu::Registers unregistered{.rdi = 0xfeed00010000ull,
                                      .rsi = 2, .rdx = 7};
    require(agc_wait_safe(engine, unregistered, video) == 0,
            "unregistered port accepted or touched invalid DCB");
    require(get<Descriptor>(engine, dcb) == before_dcb &&
                get<Packet>(engine, buffer + 0x40) == before_packet,
            "unregistered port changed state");

    const cpu::Registers null_dcb{.rdi = 0, .rsi = 1, .rdx = 0};
    reject_exact([&] { agc_wait_safe(engine, null_dcb, video); },
                 "invalid_agc_command_buffer", "null DCB accepted");
    const cpu::Registers null_unregistered{.rdi = 0, .rsi = 2, .rdx = 0};
    reject_exact([&] { agc_wait_safe(engine, null_unregistered, video); },
                 "invalid_agc_command_buffer", "null DCB with unregistered handle accepted");
}

void test_failure_atomicity() {
    auto backend = cpu::unicorn();
    auto& engine = *backend;
    engine.map(dcb, page, 6);
    engine.map(buffer, page, 6);
    engine.protect_data(buffer, page, 6);
    services::VideoOut video;
    require(video.open(255, 0, 0, 0) == 1, "video port registration");
    const cpu::Registers args{.rdi = dcb, .rsi = 1, .rdx = 0x44};

    set_dcb(engine, buffer + 0x40, buffer + 0x48);
    put(engine, buffer + 0x40, uint32_t{0xa5a5a5a5});
    const auto before_capacity = get<Descriptor>(engine, dcb);
    reject_exact([&] { agc_wait_safe(engine, args, video); },
                 "unsupported_agc_command_capacity", "short DCB accepted");
    require(get<Descriptor>(engine, dcb) == before_capacity &&
                get<uint32_t>(engine, buffer + 0x40) == 0xa5a5a5a5,
            "capacity failure changed DCB or output");

    set_dcb(engine, buffer + 0x40);
    put(engine, buffer + 0x40, Packet{0xa5a5a5a5, 0xa5a5a5a5, 0xa5a5a5a5, 0xa5a5a5a5});
    const auto before_protected = get<Descriptor>(engine, dcb);
    const auto before_protected_packet = get<Packet>(engine, buffer + 0x40);
    engine.protect_data(buffer, page, 4);
    reject_exact([&] { agc_wait_safe(engine, args, video); },
                 "agc_packet_unwritable", "protected output accepted");
    require(get<Descriptor>(engine, dcb) == before_protected &&
                get<Packet>(engine, buffer + 0x40) == before_protected_packet,
            "protected output changed DCB or packet");
}

void test_binding() {
    constexpr uint64_t trap = 0x4000;
    loader::Binding binding;
    binding.symbol = "MWiElSNE8j8#B#C";
    binding.type = 7;
    binding.value = trap;
    binding.required = {"libSceAgc.prx", 0x209, "257/1", loader::SymbolKind::function,
                        binding.symbol};
    binding.selected = loader::Provider{binding.required, loader::ProviderSource::runtime, trap};
    binding.decision = loader::BindingDecision::bound;
    require(wait_safe_binding(binding, trap), "wait-safe binding rejected");
    require(!wait_safe_binding(binding, trap + 1), "wrong wait-safe trap accepted");
    binding.deferred = true;
    require(!wait_safe_binding(binding, trap), "deferred wait-safe binding accepted");
    binding.deferred = false;
    binding.required.module = "libSceAgcDriver.prx";
    require(!wait_safe_binding(binding, trap), "wrong wait-safe module accepted");
}
}

int main() {
    test_packets_and_port_validation();
    test_failure_atomicity();
    test_binding();
}
