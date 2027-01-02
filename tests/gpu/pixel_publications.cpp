#include "pixel_replay.hpp"

#include <iostream>
#include <iterator>

using namespace ps5::gpu;

// Expose every completed attachment from one replay to the independent
// fixture, including writes made before a later validation failure.
int main() try {
    const std::vector<uint8_t> bytes(std::istreambuf_iterator<char>{std::cin}, {});
    const auto capture = decode_submission(bytes);
    std::vector<uint8_t> final;
    ImageView layout{};
    auto write = [](Address address, const std::vector<uint8_t>& pixels) {
        std::cout.write(reinterpret_cast<const char*>(&address), sizeof(address));
        std::cout.write(reinterpret_cast<const char*>(pixels.data()), pixels.size());
    };
    if (int rc = replay_pixel(capture, final, &layout, write)) return rc;
    write(layout.address, final);
    return std::cout ? 0 : 1;
} catch (const Error& error) {
    std::cerr << error.reason << '\n';
    return 1;
}
