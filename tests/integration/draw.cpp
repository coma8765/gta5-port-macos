#include "guest.hpp"

#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace ps5;

static void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

int main(int argc, char** argv) try {
    check(argc == 2, "expected draw fixture directory");
    const std::filesystem::path directory = argv[1];
    unsigned submits = 0, flips = 0;
    auto run = [&](const auto& path, char variant, int submit_result = 0, int flip_result = 0) {
        const bool b = variant == 'B';
        return runtime::run_draw(path, variant, [&](const gpu::Triangle& draw, float gain) {
            ++submits;
            check(draw.fence == (b ? 8 : 7) && gain == (b ? 0.5f : 1.f), "wrong draw");
            check(draw.texture[0] == (b ? 100 : 220) && draw.texture[1] == (b ? 200 : 40),
                  "wrong texture");
            return submit_result;
        }, [&](unsigned fence) {
            ++flips;
            check(fence == (b ? 8 : 7), "wrong flip");
            return flip_result;
        });
    };
    for (char variant : {'A', 'B'})
        check(run(directory, variant) == 0, "draw failed");
    check(submits == 2 && flips == 2, "missing flip");
    check(run(directory, 'A', 9) == 9 && flips == 2, "flipped after failed submit");
    check(run(directory, 'B', 0, 10) == 10 && flips == 3, "lost flip failure");

    auto negative = directory / "negative";
    std::filesystem::create_directories(negative);
    auto reject = [&](unsigned at, uint32_t value, std::string_view reason, unsigned offset) {
        auto file = negative / "drawA.bin";
        std::filesystem::copy_file(directory / "drawA.bin", file,
                                   std::filesystem::copy_options::overwrite_existing);
        std::fstream data(file, std::ios::in | std::ios::out | std::ios::binary);
        data.seekp(at);
        data.write(reinterpret_cast<const char*>(&value), sizeof(value));
        data.close();
        check(bool(data), "failed to patch negative fixture");
        try {
            run(negative, 'A');
            throw std::runtime_error("accepted invalid draw");
        } catch (const gpu::Error& e) {
            check(e.reason == reason && e.offset == offset, "wrong draw diagnostic");
        }
        check(submits == 4 && flips == 3, "submitted invalid draw");
    };
    // Cross the final mapped page with each of the three submit arguments.
    reject(144, 0x2ffc, "command_range", 0);
    reject(152, 0x2ffc, "shader_range", 0);
    reject(160, 0x2ffc, "texture_range", 4);
    constexpr unsigned commands = 256;
    reject(commands + 4*4, 0x3000, "missing_range", 0);
    reject(commands + 7*4, 0xc001ff00, "unsupported_operation", 7);
    reject(commands + 19*4, 0x7fc00000, "invalid_gain", 1);
    check(run(directory, 'A') == 0 && flips == 4, "restart failed");
    return 0;
} catch (const gpu::Error& e) {
    std::cerr << e.reason << " offset=" << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return std::string_view(e.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
