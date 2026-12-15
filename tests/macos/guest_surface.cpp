#include "macos/guest_surface.hpp"
#include "macos/pad_channel.hpp"
#include "services/video_attribute.hpp"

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
    PadChannel channel;
    uint64_t timestamp = 0;
    PadChannel::Cursor consumed;
    keyboard.observe([&](auto sample, bool reset, bool motion) { channel.publish(sample, reset, motion); });
    pad.bind([&] { return channel.sample(consumed, ++timestamp); });
    auto step = [&](uint8_t green) {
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
    keyboard.key(49, false); // A complete tap between guest reads.
    step(0x40);
    step(0);
    keyboard.key(49, true);
    keyboard.reset();
    step(0);
    keyboard.key(49, true);
    keyboard.key(49, false);
    keyboard.reset();
    keyboard.key(49, true);
    keyboard.key(49, false);
    step(0x40);
    step(0);
    step(0); // No replay of the pre-reset tap.
    // If the guest observed the hold, it must also observe focus loss
    // before the next tap. Check both one tap and a full queue of taps.
    for (int taps : {1, 16}) {
        keyboard.key(49, true);
        step(0x40);
        keyboard.reset();
        for (int i = 0; i < taps; ++i) {
            keyboard.key(49, true);
            keyboard.key(49, false);
        }
        step(0);
        for (int i = 0; i < taps; ++i) {
            step(0x40);
            step(0);
        }
    }
    // A controller disconnect leaves a keyboard button held. This reset
    // already matches the guest snapshot and must not delay the release.
    keyboard.key(49, true);
    step(0x40);
    channel.publish(keyboard.sample(0), true);
    keyboard.key(49, false);
    step(0);
    for (int i = 0; i < 40; ++i) keyboard.key(49, !(i % 2));
    step(0); // Overrun converges on released, not a stuck key.
}

static void capture_pair(cpu::Engine& engine) {
    constexpr uint64_t first = 0x52000000, second = first + tiled_frame_bytes;
    constexpr uint64_t attribute = 0x404000, entries = attribute + 128;
    services::VideoOut video;
    services::VideoBuffers buffers;
    auto handle = video.open(255, 0, 0, 0);
    auto reject = [&](uint32_t port, uint32_t index, std::string_view expected) {
        try {
            GuestSurface::capture(engine, buffers, port, index);
        } catch (const std::runtime_error& error) {
            if (error.what() == expected) return;
            throw;
        }
        throw std::runtime_error("invalid registered capture");
    };
    reject(handle, 0, "unregistered_video_buffer");
    engine.map(first, tiled_frame_bytes, 6);
    engine.map(second, tiled_frame_bytes, 6);
    services::video_attribute(engine.memory(), attribute, 0x8000000022000000ULL, 0, 3840, 2160, 0, 0, 0);
    engine.write(entries, std::bit_cast<std::array<uint8_t, 64>>(
        std::array<uint64_t, 8>{first, 0, 0, 0, second}));
    buffers.register_buffers(engine.memory(), video, handle, 0, 0, entries, 2, attribute, 0, 0,
        [](uint64_t addr, uint64_t size) {
            return (addr == first || addr == second) && size == tiled_frame_bytes;
        });
    // The registration owns its descriptor copy. Clear the caller's storage.
    engine.write(attribute, std::array<uint8_t, 192>{});
    reject(handle + 1, 0, "unregistered_video_buffer");
    reject(handle, 2, "unregistered_video_buffer");
    engine.protect_data(first, tiled_frame_bytes, 6);
    reject(handle, 1, "unavailable_guest_surface");
    engine.protect_data(second, tiled_frame_bytes, 6);
    engine.write(first, std::array<uint8_t, 4>{42, 0, 0, 255});
    engine.write(second, std::array<uint8_t, 4>{73, 0, 0, 255});
    auto selected = GuestSurface::capture(engine, buffers, handle, 1);
    engine.write(second, std::array<uint8_t, 4>{});
    if (selected.frame().pixels[0] != 73 || selected.frame().pitch_bytes != 15360)
        throw std::runtime_error("lost registered snapshot");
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
    capture_pair(*cpu);
    cpu.reset();
    if (snapshot.frame().pitch_bytes != 8 || snapshot.frame().pixels.size() != 16) return 1;
    std::array<uint8_t, 16> out{};
    copy_bgra(snapshot.frame(), out);
    return out != std::array<uint8_t, 16>{3, 2, 1, 4, 7, 6, 5, 8, 11, 10, 9, 12, 15, 14, 13, 16};
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
