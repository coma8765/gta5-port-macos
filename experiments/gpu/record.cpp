#include "guest.hpp"
#include "readback.hpp"
#include "gpu/capture.hpp"
#include "save.hpp"

#include <iostream>
#include <string_view>

using namespace ps5::gpu;

int main(int argc, char** argv) try {
    const bool raw = argc == 5 && std::string_view(argv[4]) == "--submission";
    if ((argc != 4 && !raw) || std::string_view(argv[2]).size() != 1) {
        std::cerr << "usage: gpu_record DRAW_DIRECTORY A|B|M NEW_CAPTURE [--submission] > original.rgba\n";
        return 2;
    }
    const char variant = argv[2][0];
    ps5::runtime::DrawGuest guest(argv[1], variant);
    guest.session.start_capture(1);
    MetalRenderer renderer;
    std::vector<Readback> frames(!raw && variant == 'M' ? 3 : 1);
    for (auto& pixels : frames) {
        auto submit = [&](const Triangle& draw, const ShaderPair& shaders) {
            Readback clear;
            return renderer.render(draw, shaders, clear, pixels);
        };
        int rc;
        try {
            rc = guest.run(submit, [](unsigned) { return 0; });
        } catch (const Error&) {
            if (raw && guest.session.last_submission())
                save_capture(argv[3], encode_submission(*guest.session.last_submission()));
            throw;
        }
        if (raw) save_capture(argv[3], encode_submission(*guest.session.last_submission()));
        if (rc) return rc;
    }
    if (!raw) save_capture(argv[3], encode_capture(guest.session.capture()));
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
