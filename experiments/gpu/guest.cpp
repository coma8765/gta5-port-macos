#include "guest.hpp"

#include <fstream>
#include <stdexcept>

namespace ps5::runtime {
int run_draw(const std::filesystem::path& directory, char variant,
             const Submit& submit, const Flip& flip) {
    if (variant != 'A' && variant != 'B') throw std::invalid_argument("unknown_draw_variant");
    const bool b = variant == 'B';
    std::ifstream input(directory / (b ? "drawB.bin" : "drawA.bin"), std::ios::binary);
    constexpr size_t page = 4096;
    std::array<uint8_t, page + 16> image{};
    if (!input.read(reinterpret_cast<char*>(image.data()), image.size()) || input.peek() != EOF)
        throw std::runtime_error("invalid_draw_fixture");

    // Raw layout of draw.S, with a distinct load address and TLS base for B.
    const uint64_t base = b ? 0x200001000 : 0x100001000;
    auto engine = cpu::unicorn();
    engine->map(base, page, 5);
    engine->map(base + page, page, 4);
    engine->write(base, image);
    auto thread = engine->create({.rip = base, .fs = b ? base + 128 : 0});
    Session session(*engine, std::array{thread}, 2, 32,
                    std::chrono::steady_clock::now() + std::chrono::seconds(10));
    return session.dispatch_draw({base + 64, base + 65}, {base + 96, base + 97},
                                 submit, flip);
}
}
