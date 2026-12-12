#include "guest.hpp"

#include <algorithm>
#include <fstream>
#include <stdexcept>

namespace ps5::runtime {
namespace {
#include "drawA.inc"
#include "drawB.inc"
constexpr size_t page = 4096;
static_assert(sizeof(drawA_bin) == page + 16 && sizeof(drawB_bin) == page + 16);

std::unique_ptr<cpu::Engine> load(const std::filesystem::path& directory, char variant, uint64_t base) {
    if (variant != 'A' && variant != 'B') throw std::invalid_argument("unknown_draw_variant");
    const bool b = variant == 'B';
    std::ifstream input(directory / (b ? "drawB.bin" : "drawA.bin"), std::ios::binary);
    std::array<uint8_t, page + 16> image{};
    const auto& expected = b ? drawB_bin : drawA_bin;
    // Compare the entire snapshot with the embedded build output before creating
    // the engine. Never reopen a caller-supplied path after verification.
    if (!input.read(reinterpret_cast<char*>(image.data()), image.size()) || input.peek() != EOF ||
        input.bad() || !std::ranges::equal(image, expected))
        throw std::runtime_error("invalid_draw_fixture");

    auto engine = cpu::unicorn();
    engine->map(base, page, 5);
    engine->map(base + page, page, 4);
    engine->write(base, image);
    return engine;
}
}

DrawGuest::DrawGuest(const std::filesystem::path& directory, char variant)
    : base(variant == 'B' ? 0x200001000 : 0x100001000),
      engine(load(directory, variant, base)),
      session(*engine, std::array{engine->create({.rip = base, .fs = variant == 'B' ? base + 128 : 0})},
              2, 32, std::chrono::steady_clock::now() + std::chrono::seconds(10)) {}

int DrawGuest::run(const Submit& submit, const Flip& flip, const PresentFrame& present) {
    return session.dispatch_draw({base + 64, base + 65}, {base + 96, base + 97}, submit, flip, present);
}
}
