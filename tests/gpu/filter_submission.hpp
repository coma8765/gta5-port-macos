#pragma once
#include "filter_fixture.hpp"
#include "gpu/shader/filter.hpp"
#include "observed_fixture.hpp"

#include <stdexcept>

// Reuse the first draw's single attribute, texture, sampler and 91-record
// descriptor. The registered code allocation must contain either filter.
inline void set_filter_submission(ps5::gpu::SubmissionCapture& capture, ps5::gpu::FilterAxis axis) {
    using namespace ps5::gpu;
    auto bytes = [&](Address address) -> auto& {
        auto it = std::ranges::find(capture.resources, address, &Resource::address);
        if (it == capture.resources.end()) throw std::runtime_error("missing filter fixture resource");
        return it->bytes;
    };
    const std::span<const Word> program = axis == FilterAxis::horizontal
        ? std::span<const Word>(batch_shaders::horizontal_filter)
        : std::span<const Word>(batch_shaders::vertical_filter);
    auto& code = bytes(0x300040000);
    auto& header = bytes(0x300050000);
    const Word length = (program.size_bytes() + 15) & ~15u;
    if (header.size() < 72) throw std::runtime_error("short filter header");
    std::memcpy(header.data()+68, &length, sizeof(length));
    code.assign(length, 0);
    std::memcpy(code.data(), program.data(), program.size_bytes());

    constexpr Address scalar = 0x15000 + 0x584;
    constexpr float spacing = 1.375f;
    std::erase_if(capture.resources, [](const auto& r) { return r.address == scalar; });
    Resource step{scalar, std::vector<uint8_t>(sizeof(spacing))};
    std::memcpy(step.bytes.data(), &spacing, sizeof(spacing));
    capture.resources.push_back(std::move(step));
}
