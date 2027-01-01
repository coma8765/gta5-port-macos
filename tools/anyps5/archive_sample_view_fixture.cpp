// Portable companion to volume_diagnostic.py. Input is the generated 15-word
// user bank followed by the padded volume. Output is a CPU reference texel.
#include "archive_sample_view_test.hpp"
#include <bit>
#include <cmath>
#include <iostream>

int main() try {
    using namespace archive_graphics;
    using namespace ps5::gpu;
    check_pixel_bindings();
    std::array<Word,15> user{};
    if (!std::cin.read(reinterpret_cast<char*>(user.data()), sizeof(user))) return 1;
    std::array<uint8_t,1024> storage{};
    std::cin.read(reinterpret_cast<char*>(storage.data()), storage.size());
    const auto data = std::span(storage).first(std::cin.gcount());
    if (std::cin.bad() || std::cin.peek() != EOF) return 1;
    const std::array memory{Snapshot{0x70000, data}};
    MetalStage ps;
    ps.user_words = 15;
    const auto prefix = pixel_user_prefix(ps, 15u << 1, user, 0);
    const auto view = resolve_sample({{-1,0}, {-1,8}, true}, {}, {}, user, memory);
    if (view.image.width != 2 || view.image.height != 2 || view.image.row_bytes != 256 ||
        view.depth > 2 || view.image.bytes.size() != data.size()) return 1;
    auto nearest = [&](unsigned index, unsigned extent) {
        const auto coord = std::bit_cast<float>(prefix[index]);
        if (!std::isfinite(coord)) throw std::runtime_error("invalid fixture coordinate");
        return unsigned(std::clamp(std::floor(coord * extent), 0.f, float(extent - 1)));
    };
    const auto offset = nearest(14, view.depth) * view.slice_bytes() +
                        nearest(13, view.image.height) * view.image.row_bytes +
                        nearest(12, view.image.width) * 4;
    return std::cout.write(reinterpret_cast<const char*>(view.image.bytes.data()+offset), 4) ? 0 : 1;
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
}
