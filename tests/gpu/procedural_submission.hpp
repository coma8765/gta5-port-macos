#pragma once
#include "observed_fixture.hpp"
#include "procedural_fixture.hpp"

#include <algorithm>
#include <stdexcept>

// The first generated draw already binds the same two scalar buffers,
// normalized texture and UV route. Keep the registration and allocation.
inline void set_procedural_submission(ps5::gpu::SubmissionCapture& capture) {
    using namespace ps5::gpu;
    auto replace = [&](Address address, const auto& data) {
        auto it = std::ranges::find(capture.resources, address, &Resource::address);
        if (it == capture.resources.end() || it->bytes.size() < sizeof(data))
            throw std::runtime_error("missing procedural fixture resource");
        std::ranges::fill(it->bytes, 0xcd);
        std::memcpy(it->bytes.data(), &data, sizeof(data));
    };
    replace(0x300040000, procedural_fixture);
    replace(0x16000, std::array{2.0f, 4.0f});
    replace(0x15570, 0.125f);
}
