#pragma once

#include "scoped_append.hpp"
#include "runtime/agc_interpolant.hpp"
#include "services/live_reuse.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace ps5::runtime::live_profile {
inline constexpr std::array<std::string_view, 2> scoped_interp_nids{
    "HV4j+E0MBHE", // sceAgcCreateInterpolantMapping_0100
    "k0E7vkgqAuE", // sceAgcUpdateInterpolantMapping_0100
};

namespace scoped_interp_detail {
// AnyPS5 7251c7a8 SceShaders.hpp, relocated 64-bit guest Shader.
struct Header {
    uint8_t prefix[48];
    uint64_t inputs, outputs;
    uint8_t sizes[16];
    uint32_t input_count;
    uint16_t scratch, output_count;
    uint8_t tail[8];
};
static_assert(sizeof(Header) == 96 && offsetof(Header, inputs) == 48 &&
              offsetof(Header, input_count) == 80 && offsetof(Header, output_count) == 86);

// Shader/src/{InterpolantMapping,ShaderUtils}.cpp. Both _0100 entries use
// the low default in bits 8:9, even for high-only half inputs.
inline uint32_t mapping(uint32_t input, const std::vector<uint32_t>& outputs, bool split = false) {
    const auto it = std::find_if(outputs.begin(), outputs.end(), [input](uint32_t output) {
        return (input & 0xffu) == (output & 0xffu);
    });
    const bool matched = it != outputs.end();
    uint32_t value = (input >> 20) & 0x300u;
    // CreateInterpolantValueSplitF16 (_10000) remaps the high-only lane
    // to the low default and takes presence from the high producer bit.
    if (split && (input & 0x00300000u) == 0x00200000u) {
        value = 0x02080000u | ((input >> 9) & 0x00600000u) | ((input >> 22) & 0x300u);
        if (!matched || !(*it & 0x00200000u)) value |= 0x20u;
    } else if (input & 0x00300000u) {
        const auto common = matched ? input & *it : 0u;
        value |= 0x80000u | ((input << 4) & 0x03000000u) | ((input >> 9) & 0x00600000u);
        if (!(common & 0x00100000u)) value |= 0x20u;
        if (!(common & 0x00200000u)) value |= 0x00100000u;
    } else if (!matched || (input & 0x01000000u)) {
        value |= 0x20u;
    }
    if (matched) {
        value |= (*it >> 8) & 31u;
        if (input & 0x01400000u) value |= 0x400u;
    }
    return value;
}
}

// Produce guest register pairs only. Host driver shader preparation belongs
// to the renderer and is not represented by this register array.
inline uint64_t scoped_interp(cpu::Engine& engine, std::string_view nid,
                              const cpu::Registers& r, ScopedStackBounds) {
    const bool split = nid == interpolant_nid || nid == services::agc_state_nids[2];
    const bool create = nid == interpolant_nid || nid == scoped_interp_nids[0];
    if (!create && !split && nid != scoped_interp_nids[1]) throw std::runtime_error("unsupported_scoped_interp");
    if (!r.rdi || (!create && !r.rdx)) throw std::runtime_error("invalid_scoped_interp");
    auto& memory = engine.memory();
    auto read = [&](uint64_t at, void* data, size_t bytes) {
        if (!at || at > UINT64_MAX - bytes ||
            memory.read(at, {static_cast<uint8_t*>(data), bytes}) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_scoped_interp");
    };
    scoped_interp_detail::Header ps{};
    if (r.rdx) read(r.rdx, &ps, sizeof(ps));
    if (ps.input_count > 32) throw std::runtime_error("invalid_scoped_interp");
    if (!create && !ps.input_count) return 0;

    std::array<uint32_t, 32> inputs{};
    std::vector<uint32_t> outputs;
    if (ps.input_count) {
        scoped_interp_detail::Header producer{};
        read(r.rsi, &producer, sizeof(producer));
        read(ps.inputs, inputs.data(), ps.input_count * sizeof(uint32_t));
        outputs.resize(producer.output_count);
        if (!outputs.empty()) read(producer.outputs, outputs.data(), outputs.size() * sizeof(uint32_t));
    }

    // Stage all pairs before the single checked write, including when the
    // destination aliases a semantic array. Update preserves the tail.
    const auto count = create ? 32u : ps.input_count;
    std::array<uint32_t, 64> pairs{};
    for (uint32_t i = 0; i < count; ++i) {
        pairs[2 * i] = 0x191u + i;
        pairs[2 * i + 1] = i < ps.input_count ? scoped_interp_detail::mapping(inputs[i], outputs, split) : i;
    }
    const auto bytes = 2 * count * sizeof(uint32_t);
    if (r.rdi > UINT64_MAX - bytes ||
        memory.write(r.rdi, {reinterpret_cast<const uint8_t*>(pairs.data()), bytes}) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_scoped_interp");
    return 0;
}
}
