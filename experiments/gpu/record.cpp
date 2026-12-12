#include "guest.hpp"
#include "readback.hpp"
#include "gpu/capture.hpp"

#include <cstdio>
#include <iostream>
#include <string_view>

using namespace ps5::gpu;

int main(int argc, char** argv) try {
    if (argc != 4 || std::string_view(argv[2]).size() != 1) {
        std::cerr << "usage: gpu_record DRAW_DIRECTORY A|B|M NEW_CAPTURE > original.rgba\n";
        return 2;
    }
    const char variant = argv[2][0];
    ps5::runtime::DrawGuest guest(argv[1], variant);
    guest.session.start_capture(1);
    MetalRenderer renderer;
    std::vector<Readback> frames(variant == 'M' ? 3 : 1);
    for (auto& pixels : frames) {
        auto submit = [&](const Triangle& draw, const ShaderPair& shaders) {
            Readback clear;
            return renderer.render(draw, shaders, clear, pixels);
        };
        if (int rc = guest.run(submit, [](unsigned) { return 0; })) return rc;
    }

    // Publish only after the last flip. Never overwrite a fixture or an earlier run.
    const auto bytes = encode_capture(guest.session.capture());
    auto* file = std::fopen(argv[3], "wbx");
    if (!file) throw std::runtime_error("capture_create_failed");
    const auto written = std::fwrite(bytes.data(), 1, bytes.size(), file);
    if (std::fclose(file) || written != bytes.size())
        throw std::runtime_error("capture_write_failed");
    for (const auto& pixels : frames)
        std::cout.write(reinterpret_cast<const char*>(pixels.data()), pixels.size());
    return std::cout.flush() ? 0 : 1;
} catch (const Error& error) {
    std::cerr << error.reason << " offset=" << error.offset << '\n';
    return 1;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return std::string_view(error.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
