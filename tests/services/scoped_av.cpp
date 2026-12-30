#include "services/scoped_av.hpp"

using namespace ps5;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("scoped av at " + std::to_string(line));
}

constexpr uint64_t p = 0x400000000, out = p + 600, uri = p + 632;
constexpr uint32_t invalid = 0x806a0001, failed = 0x806a0002;
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 640> data{};
    bool denied{};
    cpu::CopyResult read(uint64_t a, std::span<uint8_t> to) override {
        if (a-p > data.size() || to.size() > data.size()-(a-p)) return cpu::CopyResult::unmapped;
        std::memcpy(to.data(), data.data()+(a-p), to.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t a, std::span<const uint8_t> from) override {
        if (denied) return cpu::CopyResult::protected_access;
        if (a-p > data.size() || from.size() > data.size()-(a-p)) return cpu::CopyResult::unmapped;
        std::memcpy(data.data()+(a-p), from.data(), from.size());
        return cpu::CopyResult::ok;
    }
    void put(uint64_t a, auto value) {
        std::memcpy(data.data()+(a-p), &value, sizeof(value));
    }
    uint64_t token() {
        uint64_t value{};
        std::memcpy(&value, data.data()+(out-p), 8);
        return value;
    }
};
}

int main() {
    Memory m;
    services::ScopedAv av;
    auto call = [&](std::string_view nid, uint64_t a, uint64_t b=0, uint64_t c=0) {
        return av.dispatch(nid, m, {.rdi=a, .rsi=b, .rdx=c});
    };
    auto check_log = [&](uint64_t callback, uint64_t user) {
        auto inspect = [&](const auto&, uint64_t, const auto& logger) {
            check(logger == std::array<uint64_t,2>{callback, user});
        };
        av.checkpoint(inspect);
    };
    check(!call("eBTreZ84JFY", p+8, 91));
    check_log(p+8, 91);
    check(!call("eBTreZ84JFY", 0, 41));
    check_log(0, 0);
    check(!call("eBTreZ84JFY", p, 42));
    check(call("aS66RI0gGgo", 0) == 0 && call("aS66RI0gGgo", p+521) == 0);
    m.put(p+112, UINT64_MAX);
    check(call("aS66RI0gGgo", p) == 0);
    m.put(p+112, uri);
    m.put(uri, 0x00676e65u);
    auto handle = call("aS66RI0gGgo", p);
    check(handle != 0);
    check(call("wwM99gjFf1Y", 0) == 0xffffffff806a0001ull);
    check(call("wwM99gjFf1Y", handle) == 0);
    check(call("HD1YKVU26-M", handle, p+508) == 0);
    check(call("HD1YKVU26-M", handle, p+509) == invalid);
    check(call("k-q+xOxdc3E", handle, 1) == 0);
    check(call("k-q+xOxdc3E", handle, 2) == invalid);
    check(call("OVths0xGfho", handle, 1) == 0);
    check(call("KMcEa+rHsIo", handle, uri) == failed);
    check(call("KMcEa+rHsIo", handle, 0) == invalid);
    m.put(uri, UINT64_MAX);
    check(call("KMcEa+rHsIo", handle, uri) == invalid);
    m.put(p, uri);
    m.put(p+8, 8u);
    check(call("x8uvuFOPZhU", handle, 0, p) == failed);
    check(call("x8uvuFOPZhU", handle, 1, p) == invalid);
    m.put(p+8, 9u);
    check(call("x8uvuFOPZhU", handle, 0, p) == invalid);
    m.put(p, UINT64_MAX);
    check(call("x8uvuFOPZhU", handle, 0, p) == invalid);
    const auto saved = m.data;
    for (auto nid : {"Wnp1OVcrZgk", "JdksQu8pNdQ", "UbQoYawOsfY"})
        check(!call(nid, handle, p) && !call(nid, 0, p));
    check(call("d8FcbzfAdQw", handle, 0, uri) == invalid);
    check(call("d8FcbzfAdQw", handle, 0, p) == failed);
    check(call("ctTAcF5DiKQ", 0, 0, p) == invalid);
    check(call("ctTAcF5DiKQ", handle, 0, p+536) == failed);
    check(call("ctTAcF5DiKQ", handle, 0, p+537) == invalid);
    check(call("ctTAcF5DiKQ", handle, 0, UINT64_MAX-102) == invalid);
    check(call("N6Oy-EjduiY", 0) == invalid && !call("N6Oy-EjduiY", handle, 100, 200));
    check(call("buMCiJftcfw", handle, 0, 1) == failed);
    for (auto nid : {"BOVKAzRmuTQ", "ODJK2sn9w4A", "XC9wM+xULz8", "9y5v+fGN4Wk",
                     "w5moABNwnRY", "av8Z++94rs0", "ET4Gr-Uu07s", "ZC17w3vB5Lo", "hdTyRzCXQeQ"})
        check(call(nid, handle) == failed && call(nid, 0) == invalid);
    check(m.data == saved);
    check(call("NkJwDzKmIlw", handle) == 0 && call("NkJwDzKmIlw", handle) == invalid);
    check_log(p, 42); // Closing a player leaves the module callback registered.
    for (auto nid : {"N6Oy-EjduiY", "buMCiJftcfw", "ctTAcF5DiKQ"})
        check(call(nid, handle, 0, p) == invalid);

    m.data.fill(0);
    m.put(p, 0x230ull);
    m.put(p+104, UINT64_MAX);
    check(call("o9eWRkSL+M4", p, out) == invalid);
    m.put(p+104, 0ull);
    m.put(p+128, 0x230ull);
    check(call("o9eWRkSL+M4", p+128, out) == invalid);
    m.denied = true;
    check(call("o9eWRkSL+M4", p, out) == invalid && !m.token());
    m.denied = false;
    check(call("o9eWRkSL+M4", p, out) == 0);
    check(m.token() != handle && m.token() && call("hdTyRzCXQeQ", m.token()) == failed);
    for (int i=0; i<15; ++i) check(call("aS66RI0gGgo", p));
    const auto previous = m.token();
    check(call("aS66RI0gGgo", p) == 0);
    check(call("o9eWRkSL+M4", p, out) == 0x806a0003 && m.token() == previous);
    av.reset();
    check_log(0, 0);
    check(call("NkJwDzKmIlw", previous) == invalid);
    check(call("o9eWRkSL+M4", p, out) == 0 && m.token() != previous);
}
