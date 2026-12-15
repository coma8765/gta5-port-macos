#pragma once
#include "color_fixture.hpp"
#include "observed_fixture.hpp"

#include <algorithm>
#include <stdexcept>

// Keep the registered 400-byte allocation and poison the unused tail.
// The phase and RGBA loads are independent snapshots of the same V#.
inline void set_color_submission(ps5::gpu::SubmissionCapture& c) {
    using namespace ps5::gpu;
    auto replace = [&](Address address, const auto& value) {
        auto it = std::ranges::find(c.resources, address, &Resource::address);
        if (it == c.resources.end() || it->bytes.size() < sizeof(value))
            throw std::runtime_error("missing color fixture resource");
        std::ranges::fill(it->bytes, 0xcd);
        std::memcpy(it->bytes.data(), &value, sizeof(value));
    };
    replace(0x300040000, color_fixture);
    replace(0x16000, std::array{2.0f, 4.0f});
    replace(0x15570, 0.125f);
    constexpr std::array rgba{0.25f, 0.5f, 0.75f, 1.0f};
    c.resources.push_back({0x154e0, std::vector<uint8_t>(sizeof(rgba))});
    replace(0x154e0, rgba);
}
