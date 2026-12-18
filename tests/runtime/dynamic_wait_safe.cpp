#include "runtime/agc_wait_safe.hpp"

#include <array>
#include <bit>
#include <stdexcept>

using namespace ps5;
using namespace ps5::runtime;

namespace {
constexpr uint64_t page = 16 * 1024;
constexpr uint64_t dcb = 0x100000;
constexpr uint64_t base = 0x200000;
constexpr uint64_t cursor = base + 0x100;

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

void rejects(auto&& action, const char* message) {
    try { action(); }
    catch (const std::runtime_error&) { return; }
    throw std::runtime_error(message);
}

void binding() {
    constexpr uint64_t trap = 0x4000;
    loader::Binding b{};
    b.type = 7;
    b.value = trap;
    b.symbol = "MWiElSNE8j8#B#C";
    b.required = {"libSceAgc.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    b.decision = loader::BindingDecision::bound;
    require(wait_safe_binding(b, trap) && !wait_safe_binding(b, trap + 1), "wrong wait binding");
    b.symbol = b.selected->identity.identifier = b.required.identifier = "VmW0Tdpy420#B#C";
    require(!wait_safe_binding(b, trap), "wait-reg-mem binding accepted");
}
}

int main() {
    binding();
    auto backend = cpu::unicorn();
    auto& engine = *backend;
    engine.map(dcb, page, 6);
    engine.map(base, page, 6);
    engine.protect_data(base, page, 6);
    put(engine, dcb, std::array<uint64_t, 7>{base, base + page, cursor, base + page, 0, 0, 0});
    put(engine, cursor, uint32_t{0xdeadbeef});
    services::VideoOut video;

    require(agc_wait_safe(engine, {.rdi = dcb, .rsi = 0x100000002ull, .rdx = 7}, video) == 0,
            "unregistered wait was not a no-op");
    require(get<uint64_t>(engine, dcb + 16) == cursor && get<uint32_t>(engine, cursor) == 0xdeadbeef,
            "unregistered wait mutated DCB");

    require(video.open(255, 0, 0, 0) == 1, "video open failed");
    require(agc_wait_safe(engine, {.rdi = dcb, .rsi = 0x100000001ull, .rdx = 0x200000007ull}, video) == cursor,
            "registered wait packet failed");
    require(get<std::array<uint32_t, 4>>(engine, cursor) ==
                std::array<uint32_t, 4>{0xc0021018, 1, 7, 0} && get<uint64_t>(engine, dcb + 16) == cursor + 16,
            "wait packet mismatch");

    rejects([&] { agc_wait_safe(engine, {.rdi = 0, .rsi = 1, .rdx = 0}, video); },
            "null DCB accepted");
}
