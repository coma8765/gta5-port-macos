#include "services/scoped_user.hpp"

#include <cstring>

using namespace ps5;
namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_user_test_failed");
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 512> data{};
    size_t writes{};
    cpu::CopyResult read(uint64_t p, std::span<uint8_t> out) override {
        if (p > data.size() || out.size() > data.size() - p) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), data.data() + p, out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t p, std::span<const uint8_t> in) override {
        ++writes;
        if (p > data.size() || in.size() > data.size() - p) return cpu::CopyResult::unmapped;
        std::memcpy(data.data() + p, in.data(), in.size());
        return cpu::CopyResult::ok;
    }
    uint32_t word(size_t p) const {
        uint32_t value{};
        std::memcpy(&value, data.data() + p, 4);
        return value;
    }
};
}

int main() {
    constexpr std::array<std::string_view, 7> imports{
        "j3YMu1MVNNo", "CdWp0oHWGr0", "fPhymKNvK-A", "1xxcMiGu2fo",
        "yH17Q6NWtVg", "bwFjS+bX9mA", "-sD02mFDBh4"};
    static_assert(imports == services::scoped_user_nids);
    const auto& [init, initial, list, name, event, terminate, presets] = imports;
    constexpr uint32_t id = 0x10000000, invalid = 0x80960005, inactive = 0x80960002;
    constexpr uint64_t out = 64;
    Memory m;
    services::ScopedUser users, other;
    auto call = [&](std::string_view nid, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0) {
        return users.dispatch(nid, m, {.rdi = a, .rsi = b, .rdx = c});
    };
    auto priority = [&](uint32_t value) {
        check(m.write(8, std::bit_cast<std::array<uint8_t, 4>>(value)) == cpu::CopyResult::ok);
        return call(init, 8);
    };
    m.data.fill(0xaa);
    check(call(list) == inactive && call(event) == inactive && call(terminate) == inactive);
    check(call(initial) == invalid && call(initial, 510) == invalid);
    check(call(initial, out) == 0 && m.word(out) == id && m.data[out + 4] == 0xaa);
    check(call(init, UINT64_MAX) == invalid && priority(255) == invalid && priority(768) == invalid);
    check(call(list, out) == inactive && priority(256) == 0 && priority(768) == invalid);
    check(call(init) == 0x80960003 && call(list) == invalid && call(list, out) == 0);
    check(m.word(out) == id && m.word(out + 4) == UINT32_MAX && m.word(out + 8) == UINT32_MAX &&
          m.word(out + 12) == UINT32_MAX && m.data[out + 16] == 0xaa);
    check(other.dispatch(event, m, {.rdi = out}) == inactive);
    check(call(event) == invalid);
    const auto before = m.data;
    bool denied = false;
    try { call(event, 508); }
    catch (const std::runtime_error& e) { denied = std::string_view(e.what()) == "scoped_user_event_write_denied"; }
    check(denied && m.data == before);
    check(call(event, out) == 0 && m.word(out) == 0 && m.word(out + 4) == id && m.word(out + 8) == UINT32_MAX);
    check(call(event, out) == 0x80960007 && call(event) == invalid);
    check(call(terminate) == 0 && call(terminate) == inactive && priority(767) == 0);
    check(call(event, out) == 0 && call(terminate) == 0);
    check(call(init) == 0 && call(terminate) == 0 && call(event, out) == inactive);

    m.data.fill(0xaa);
    check(call(name, 0) == invalid && call(name, id + 4, out, 17) == 0x80960105);
    check(call(name, id, out, UINT64_MAX) == invalid && call(name, id, out, 0) == 0x8096000a);
    const auto original = m.data;
    const auto writes = m.writes;
    check(call(name, id, out, 4097) == invalid && m.writes == writes && m.data == original);
    check(call(name, id, out, 4096) == invalid && m.writes == writes + 1 && m.data == original);
    check(m.data[out] == 0xaa && call(name, id, out, 16) == 0x8096000a);
    check(std::ranges::all_of(std::span{m.data}.subspan(out, 16), [](auto b) { return b == 0; }));
    check(m.data[out + 16] == 0xaa && call(name, id | (1ULL << 32), out, 300) == 0);
    check(!std::memcmp(m.data.data() + out, "Player", 7) && m.data[out + 300] == 0xaa);
    check(std::ranges::all_of(std::span{m.data}.subspan(out + 7, 293), [](auto b) { return b == 0; }));
    check(call(name, id + 1, out, 17) == 0 && !std::memcmp(m.data.data() + out, "Player2", 8));
    m.data.fill(0xaa);
    check(call(presets, id + 1) == invalid && call(presets, id + 1, out) == 0x80960009);
    check(call(presets, id, 480) == invalid && m.data[480] == 0xaa && m.data[out] == 0xaa);
    check(call(presets, id, out) == 0 && m.data[out + 40] == 0xaa);
    check(std::ranges::all_of(std::span{m.data}.subspan(out, 40), [](auto b) { return b == 0; }));
}
