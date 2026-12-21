#include "offline_fill_fixture.hpp"
#include "offline_fill.hpp"

#include <iostream>

using namespace ps5::gpu;
namespace {
using namespace ps5::gpu::fill_fixture;
CommandEvent dispatch(const SubmissionCapture& c) {
    return CommandReducer{}.reduce({c.commands.words, {}}).at(0);
}

void reject(bool image, std::string_view reason, auto change) {
    auto c = fixture(image);
    change(c);
    const auto cmd = dispatch(c);
    const auto original = c;
    for (bool inspect : {true, false}) {
        try {
            if (inspect) inspect_fill(c, cmd);
            else (void)offline_fill(c, cmd);
        } catch (const Error& e) {
            if (e.reason == reason && c == original) continue;
            std::cerr << "Expected " << reason << " image=" << image << " inspect=" << inspect << "\n";
            throw;
        }
        throw std::runtime_error("unsupported scalar fill accepted");
    }
}
}

int main(int argc, char** argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--metal") {
        for (bool image : {false, true}) {
            auto c = fixture(image);
            const auto cmd = dispatch(c);
            for (uint8_t value : {0x00, 0xff, 0x37}) {
                c.resources[2].bytes[0] = value;
                if (!value) std::ranges::fill(c.resources[2].bytes, 0);
                else if (!image) c.resources[2].bytes[2] = 0x8f;
                const auto before = c;
                if (offline_fill_metal(c, cmd) != offline_fill(before, cmd) || c != before)
                    throw std::runtime_error("Metal scalar fill mismatch or changed capture");
            }
            // A warm pipeline must never bypass shader validation.
            c.resources[1].bytes[4] ^= 4;
            try {
                (void)offline_fill_metal(c, cmd);
                throw std::runtime_error("accepted malformed scalar load");
            } catch (const Error& e) {
                if (std::string_view(e.reason) != "invalid_scalar_fill_load") throw;
            }
        }
        return 0;
    }
    for (bool image : {false, true}) {
        const auto c = fixture(image);
        auto expected = c.resources[3];
        for (size_t i = 0; i < (image ? 1 : expected.bytes.size()); ++i)
            expected.bytes[i] = c.resources[2].bytes[i%4];
        const auto cmd = dispatch(c);
        inspect_fill(c, cmd);
        if (c != fixture(image)) throw std::runtime_error("fill inspection changed capture");
        if (offline_fill(c, cmd) != expected || c != fixture(image))
            throw std::runtime_error("incorrect scalar fill or modified capture");
        reject(image, "missing_fill_header", [](auto& c) { c.resources[0].bytes[90] = 1; });
        reject(image, "missing_range", [](auto& c) { c.resources[2].bytes.pop_back(); });
        reject(image, "missing_range", [](auto& c) { c.resources[3].bytes.pop_back(); });
        reject(image, "invalid_fill_grid", [](auto& c) { c.commands.words.back() = 0x61; });
        reject(image, "invalid_scalar_fill_position", [](auto& c) { c.resources[1].bytes[12] ^= 2; });
        reject(image, "unsupported_scalar_fill_layout", [](auto& c) { c.commands.words[12] ^= 1; });
        reject(image, "invalid_scalar_fill_load", [](auto& c) { c.resources[1].bytes[4] ^= 4; });
        reject(image, "missing_scalar_fill_end", [image](auto& c) { c.resources[1].bytes[image ? 44 : 32] ^= 4; });
        reject(image, "invalid_scalar_fill_store", [image](auto& c) { c.resources[1].bytes[image ? 40 : 28] ^= 1; });
    }
    reject(false, "unsupported_scalar_fill_buffer", [](auto& c) { c.commands.words[17]--; });
    reject(false, "unsupported_scalar_fill_instruction", [](auto& c) { c.resources[1].bytes[16] ^= 2; });
    reject(true, "scalar_fill_conversion", [](auto& c) { c.resources[2].bytes[2] = 1; });
    reject(true, "unsupported_scalar_fill_image", [](auto& c) { c.commands.words[17] = 1; });
    reject(true, "compute_alias", [](auto& c) {
        c.commands.words[23] = Word(target);
        c.commands.words[24] = (16u << 16) | Word(target >> 32);
    });
    return 0;
} catch (const Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return std::string_view(e.reason) == "metal_unavailable" ? 77 : 1;
}
