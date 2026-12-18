#include "runtime/agc_register_range.hpp"
#include "services/memory.hpp"

using namespace ps5;
using namespace ps5::runtime;

namespace {
constexpr uint64_t base = 0x400000, size = 4 * 1024 * 1024;
constexpr uint64_t dcb = 0x100000, out = dcb + 0x100, input = dcb + 0x200;
constexpr uint64_t start = base + 0x2000;

void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}
template<class T> void put(cpu::Engine& engine, uint64_t address, const T& value) {
    engine.write(address, std::bit_cast<std::array<uint8_t, sizeof(T)>>(value));
}
template<class T> T get(cpu::Engine& engine, uint64_t address) {
    std::array<uint8_t, sizeof(T)> bytes{};
    check(engine.memory().read(address, bytes) == cpu::CopyResult::ok, "readback failed");
    return std::bit_cast<T>(bytes);
}
void reject(auto&& action, const char* message) {
    try { action(); }
    catch (const std::runtime_error&) { return; }
    throw std::runtime_error(message);
}
}

int main() {
    auto backend = cpu::unicorn();
    auto& engine = *backend;
    engine.map(dcb, 16384, 6);
    engine.map(base, size, 6);
    engine.protect_data(base, size, 6);
    using Descriptor = std::array<uint64_t, 7>;
    const Descriptor initial{base, base + size, start, base + size - 4096, 0, 0, 0};
    put(engine, dcb, initial);
    auto cursor = [&] { return get<uint64_t>(engine, dcb + 16); };

    std::array<uint32_t, 24> sentinel{}, values{};
    sentinel.fill(0xdeadbeef);
    for (size_t i = 0; i < values.size(); ++i) values[i] = 0x100 + uint32_t(i);
    put(engine, start + 8, sentinel);
    put(engine, input, values);
    check(agc_sh_register_range(engine, {.rdi = dcb, .rsi = 12, .rcx = 24}) == start &&
          cursor() == start + 104 &&
          get<std::array<uint32_t, 2>>(engine, start) == std::array{0xc0187600u, 12u} &&
          get<decltype(sentinel)>(engine, start + 8) == sentinel, "null reservation mismatch");
    auto payload = [&](uint64_t packet, uint64_t type, uint64_t dest = out) {
        return agc_packet_payload_address(engine, {.rdi = dest, .rsi = packet, .rdx = type});
    };
    check(payload(start, 7) == 0 && get<uint64_t>(engine, out) == start + 8,
          "nonzero payload type mismatch");
    check(services::guest_memcpy(engine.memory(), get<uint64_t>(engine, out), input, sizeof(values))
          == start + 8 && get<decltype(values)>(engine, start + 8) == values, "payload fill mismatch");
    check(payload(start, 1ull << 32) == 0 && get<uint64_t>(engine, out) == start + 4,
          "low-32-bit type zero mismatch");

    const auto alias = cursor();
    put(engine, alias, std::array{0x11u, 0x22u, 0x33u});
    check(agc_sh_register_range(engine, {.rsp = 0x123, .rdi = dcb, .rsi = 0xabcdef000000fffdull,
                                       .rdx = alias, .rcx = (1ull << 32) | 3}) == alias &&
          cursor() == alias + 20 &&
          get<std::array<uint32_t, 5>>(engine, alias) ==
              std::array{0xc0037600u, 0xfffdu, 0x11u, 0x22u, 0x33u}, "aliased input mismatch");
    check(payload(alias, 1) == 0 && get<uint64_t>(engine, out) == alias + 8,
          "non-profiled SH payload lookup failed");
    const auto zero = cursor();
    check(agc_sh_register_range(engine, {.rdi = dcb, .rsi = 0x12345, .rdx = UINT64_MAX, .rcx = 1ull << 32})
              == zero && cursor() == zero + 8 &&
          get<std::array<uint32_t, 2>>(engine, zero) == std::array{0xc0007600u, 0x2345u},
          "zero-count packet mismatch");

    const auto max = cursor();
    constexpr uint32_t max_count = 0x3fff;
    check(agc_sh_register_range(engine, {.rdi = dcb, .rsi = 0xc001, .rcx = max_count}) == max &&
          cursor() == max + 4 * (max_count + 2) && get<uint32_t>(engine, max) == 0xffff7600u &&
          payload(max, 0) == 0 && !get<uint64_t>(engine, out), "maximum packet mismatch");
    const auto nop = base + size - 4;
    put(engine, nop, 0xffff1000u);
    check(payload(nop, 0) == 0 && !get<uint64_t>(engine, out), "one-dword NOP extent mismatch");

    const auto end = cursor();
    const auto guard = std::array{0x1234u, 0x5678u, 0x9abcu};
    put(engine, end, guard);
    auto reject_range = [&](const cpu::Registers& args) {
        const auto before = get<Descriptor>(engine, dcb);
        reject([&] { agc_sh_register_range(engine, args); }, "invalid register range accepted");
        check(get<Descriptor>(engine, dcb) == before && get<decltype(guard)>(engine, end) == guard,
              "register rejection changed DCB or packet bytes");
    };
    reject_range({.rdi = dcb, .rcx = 0x4000});
    reject_range({.rdi = dcb, .rsi = 0x10000, .rcx = 1});
    reject_range({.rdi = dcb, .rsi = 0xffff, .rcx = 2});
    reject_range({.rdi = dcb, .rdx = 0x200000, .rcx = 1});
    reject_range({.rdi = dcb, .rdx = UINT64_MAX, .rcx = 1});
    put(engine, dcb + 24, end + 12);
    put(engine, dcb + 48, uint32_t{1});
    reject_range({.rdi = dcb, .rcx = 1});
    put(engine, dcb + 24, initial[3]);
    put(engine, dcb + 48, uint32_t{0});
    engine.protect_data(dcb, 16384, 4);
    reject_range({.rdi = dcb, .rcx = 1});
    engine.protect_data(dcb, 16384, 6);

    put(engine, out, uint64_t{0xabc});
    for (auto packet : {uint64_t{0x200000}, UINT64_MAX - 3, start + 1, end})
        reject([&] { payload(packet, 1); }, "invalid packet accepted");
    put(engine, nop, 0xc0017600u);
    reject([&] { payload(nop, 1); }, "truncated packet accepted");
    reject([&] { payload(start, 1, start + 8); }, "overlapping output accepted");
    reject([&] { payload(start, 1, UINT64_MAX - 7); }, "overflowing output accepted");
    reject([&] { payload(start, 1, out + 1); }, "unaligned output accepted");
    engine.protect_data(dcb, 16384, 4);
    reject([&] { payload(start, 1); }, "read-only output accepted");
    check(get<uint64_t>(engine, out) == 0xabc && get<decltype(values)>(engine, start + 8) == values,
          "payload rejection changed output or packet");
    return 0;
}
