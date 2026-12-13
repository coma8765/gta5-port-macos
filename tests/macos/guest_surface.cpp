#include "macos/guest_surface.hpp"

using namespace ps5;
using namespace ps5::macos;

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
    cpu.reset();
    if (snapshot.frame().pitch_bytes != 8 || snapshot.frame().pixels.size() != 16) return 1;
    std::array<uint8_t, 16> out{};
    copy_bgra(snapshot.frame(), out);
    return out != std::array<uint8_t, 16>{3, 2, 1, 4, 7, 6, 5, 8, 11, 10, 9, 12, 15, 14, 13, 16};
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
