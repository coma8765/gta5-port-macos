#include "macos/guest_surface.hpp"

using namespace ps5;
using namespace ps5::macos;

// One generated guest loop reads PadData and stores a linear RGBA pixel.
// A trap pauses the same CPU context between input changes and snapshots.
static void input_to_surface(cpu::Engine& engine) {
    constexpr uint64_t code = 0x100000, input = 0x404000, target = 0x400000;
    constexpr uint8_t program[]{
        0x8b, 0x06,                    // mov (%rsi), %eax
        0x25, 0, 0x40, 0, 0,          // and $Cross, %eax
        0x0d, 0x12, 0, 0x34, 0xff,    // or $0xff340012, %eax
        0x89, 0x07,                    // mov %eax, (%rdi)
        0xcc,                          // pause for snapshot
        0xeb, 0xef                     // restart loop
    };
    engine.map(code, 4096, 1);
    engine.write(code, program);
    auto thread = engine.create({.rip = code, .rdi = target, .rsi = input});
    services::Pad pad;
    pad.initialize();
    const auto handle = pad.open(1, 0, 0, 0);
    GuestKeyboard keyboard;
    uint64_t timestamp = 0;
    auto step = [&](uint8_t green) {
        pad.set_input(handle, keyboard.sample(++timestamp));
        if (pad.read(engine.memory(), handle, input, 1) != 1)
            throw std::runtime_error("missing controller sample");
        auto result = engine.run(thread, 8, std::chrono::steady_clock::now() + std::chrono::seconds(1));
        if (result.reason != cpu::Reason::service || result.trap_pc != code + 14)
            throw std::runtime_error("missing guest snapshot boundary");
        GuestSurface surface(engine, target, 1, 1, 4, PixelFormat::rgba8);
        std::array<uint8_t, 4> out{};
        copy_bgra(surface.frame(), out);
        if (out != std::array<uint8_t, 4>{0x34, green, 0x12, 0xff})
            throw std::runtime_error("unexpected controller-dependent pixel");
    };
    step(0);
    keyboard.key(49, true);
    step(0x40);
    keyboard.reset();
    step(0);
}

int main() try {
    constexpr uint64_t page = 16384, base = 0x400000, start = base + page - 20;
    constexpr std::array<uint8_t, 20> pixels{
        1, 2, 3, 4, 5, 6, 7, 8, 91, 92, 93, 94, 9, 10, 11, 12, 13, 14, 15, 16
    };
    auto cpu = ps5::cpu::unicorn();
    cpu->map(base, page * 2, 6);
    cpu->write(start, pixels);
    auto reject = [&](uint64_t address) {
        try {
            GuestSurface surface(*cpu, address, 2, 2, 12, PixelFormat::rgba8);
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) == "unavailable_guest_surface") return;
            throw;
        }
        throw std::runtime_error("accepted invisible surface");
    };
    reject(start);
    cpu->protect_data(base, page, 6);
    reject(start + 1);
    reject(UINT64_MAX - 8);
    GuestSurface snapshot(*cpu, start, 2, 2, 12, PixelFormat::rgba8);
    cpu->write(start, std::array<uint8_t, 20>{});
    input_to_surface(*cpu);
    cpu.reset();
    if (snapshot.frame().pitch_bytes != 8 || snapshot.frame().pixels.size() != 16) return 1;
    std::array<uint8_t, 16> out{};
    copy_bgra(snapshot.frame(), out);
    return out != std::array<uint8_t, 16>{3, 2, 1, 4, 7, 6, 5, 8, 11, 10, 9, 12, 15, 14, 13, 16};
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
