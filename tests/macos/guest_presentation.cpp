#include "macos/guest_window.hpp"
#include <iostream>
#include <vector>

int main() try {
    using namespace ps5::macos;
    using namespace std::chrono;
    GuestWindow window;
    constexpr unsigned width = 640, height = 360, pitch = 4 * width + 128;
    std::vector<uint8_t> pixels(pitch * height);
    for (unsigned y = 0; y < height; ++y) {
        for (unsigned x = 0; x < width; ++x) {
            auto offset = pitch * y + 4 * x;
            pixels[offset] = x * 255 / width;
            pixels[offset + 1] = y * 255 / height;
            pixels[offset + 2] = 128;
            pixels[offset + 3] = 255;
        }
    }
    auto deadline = steady_clock::now() + seconds(5);
    auto first = window.present({width, height, pitch, PixelFormat::rgba8, pixels}, deadline);
    if (!window.poll()) return 1;
    auto second = window.present({width, height, pitch, PixelFormat::bgra8, pixels}, deadline);
    if (!(second > first && first > 0)) return 1;
    std::cout << "Two generated frames presented in order\n";
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
