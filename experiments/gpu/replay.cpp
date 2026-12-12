#include "gpu/capture.hpp"
#include "readback.hpp"

#include <fstream>
#include <iostream>

using namespace ps5::gpu;

int main(int argc, char** argv) try {
    if (argc != 2) {
        std::cerr << "usage: gpu_replay CAPTURE > replay.rgba\n";
        return 2;
    }
    std::ifstream input(argv[1], std::ios::binary);
    if (!input) throw std::runtime_error("capture_open_failed");
    std::vector<uint8_t> bytes(max_capture_bytes + 1);
    input.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
    if (input.bad() || !input.eof()) throw std::runtime_error("capture_read_failed_or_oversize");
    bytes.resize(input.gcount());
    const auto capture = decode_capture(bytes);
    MetalRenderer renderer;
    return replay(capture, [&](const Frame& frame) {
        Readback clear, pixels;
        if (int rc = renderer.render(frame.draw, frame.shaders, clear, pixels)) return rc;
        std::cout.write(reinterpret_cast<const char*>(pixels.data()), pixels.size());
        return std::cout.flush() ? 0 : 1;
    });
} catch (const Error& error) {
    std::cerr << error.reason << " offset=" << error.offset << " address=" << error.address << '\n';
    return 1;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
