#include "samples.hpp"
#include "gpu/commands.hpp"

#include <iostream>
#include <string_view>

static int run(const std::filesystem::path& directory, const Present& present) {
    for (char variant : {'A', 'B'}) {
        DisplayFrame frame{};
        if (int rc = generated_frame(directory, variant, frame, present)) return rc;
    }
    return 0;
}

int main(int argc, char** argv) try {
    if (argc < 2 || argc > 3 || (argc == 3 && std::string_view(argv[2]) != "--present")) {
        std::cerr << "usage: gpu_frames DRAW_DIRECTORY [--present]\n";
        return 2;
    }
    if (argc == 2) return run(argv[1], {});
    return with_window([&](const Present& present) { return run(argv[1], present); });
} catch (const ps5::gpu::Error& error) {
    std::cerr << error.reason << " offset=" << error.offset << " address=" << error.address << '\n';
    return 1;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return std::string_view(error.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
