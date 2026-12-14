#include "macos/guest_keyboard.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>

using namespace ps5;

namespace {
void require(bool pass, const char* reason) {
    if (!pass) throw std::runtime_error(reason);
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 122> bytes{};
    cpu::CopyResult read(uint64_t, std::span<uint8_t>) override {
        return cpu::CopyResult::protected_access;
    }

    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> data) override {
        if (address != 1 || data.size() != 120) return cpu::CopyResult::unmapped;
        std::copy(data.begin(), data.end(), bytes.begin() + 1);
        return cpu::CopyResult::ok;
    }
};
}

int main() {
    macos::GuestKeyboard keyboard;
    services::Pad pad;
    pad.initialize();
    auto handle = pad.open(1, 0, 0, 0);
    auto check = [&](uint32_t buttons, uint8_t lx = 128, uint8_t ly = 128,
                     uint8_t rx = 128, uint8_t ry = 128) {
        Memory memory;
        memory.bytes.fill(0xa5);
        pad.set_input(handle, keyboard.sample(0x0807060504030201ull));
        require(pad.read(memory, handle, 1, 1) == 1, "pad count");

        // Independent little-endian PadData record, including surrounding guards.
        std::array<uint8_t, 122> expected{};
        expected.front() = expected.back() = 0xa5;
        auto out = expected.data() + 1;
        for (unsigned n = 0; n < 4; ++n) out[n] = (buttons >> (8 * n)) & 0xff;
        out[4] = lx;
        out[5] = ly;
        out[6] = rx;
        out[7] = ry;
        out[8] = buttons & 0x100 ? 255 : 0;
        out[9] = buttons & 0x200 ? 255 : 0;
        out[26] = 0x80;
        out[27] = 0x3f;
        out[76] = out[104] = 1;
        for (unsigned n = 0; n < 8; ++n) out[80 + n] = n + 1;
        require(memory.bytes == expected, "unexpected guest pad bytes");
    };

    check(0);
    require(!keyboard.key(0xffff, true), "consumed unknown key");
    struct Button { uint16_t code; uint32_t bit; };
    constexpr Button buttons[]{
        {3, 2}, {4, 4}, {36, 8}, {126, 16}, {124, 32}, {125, 64}, {123, 128},
        {18, 256}, {20, 512}, {12, 1024}, {14, 2048}, {9, 4096}, {7, 8192},
        {6, 16384}, {49, 16384}, {8, 32768}, {48, 1u << 20}
    };
    for (auto [code, bit] : buttons) {
        require(keyboard.key(code, true), "unhandled key");
        check(bit);
        keyboard.key(code, true, true);
        check(bit);
        keyboard.key(code, false);
        check(0);
    }

    for (uint16_t key : {0, 13, 37, 40, 126, 124, 18, 6, 49}) keyboard.key(key, true);
    check(0x4130, 0, 0, 255, 255);
    keyboard.key(49, false); // Z still holds Cross.
    check(0x4130, 0, 0, 255, 255);
    for (uint16_t key : {2, 1, 38, 34, 125, 123}) keyboard.key(key, true);
    check(0x4100); // Opposing directions cancel.
    for (uint16_t key : {0, 13, 37, 40, 126, 124, 18, 6}) keyboard.key(key, false);
    check(0xc0, 255, 255, 0, 0);

    macos::GuestKeyboard other;
    other.key(6, true);
    keyboard.reset(); // Window or first responder lost focus.
    keyboard.key(2, true, true); // Repeats after refocusing must not re-press D.
    check(0);
    require(other.sample(9).buttons == 0x4000 && other.sample(9).timestamp == 9,
            "keyboard state leaked across guest windows");
    keyboard.key(2, true);
    check(0, 255);
}
