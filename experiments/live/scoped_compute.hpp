#pragma once

#include "scoped_capture.hpp"
#include "scoped_texel.hpp"
#include "scoped_write_set.hpp"

namespace ps5::runtime::live_profile {
inline std::span<const uint8_t> scoped_input(const gpu::SubmissionCapture& capture,
                                             uint64_t address, size_t size) {
    for (const auto& resource : capture.resources)
        if (resource.address == address && resource.bytes.size() == size) return resource.bytes;
    throw std::runtime_error("missing_scoped_compute_range");
}

// Only indirect SH tables may be subranges of registered shader headers.
// Keep descriptor, scalar and program reads exact.
inline std::span<const uint8_t> scoped_chain_table(const gpu::SubmissionCapture& capture,
                                                   uint64_t address, size_t bytes) {
    std::span<const uint8_t> found;
    if (address && !(address % 4) && bytes && !(bytes % 8) && bytes <= UINT64_MAX - address) {
        for (const auto& r : capture.resources) {
            if (address < r.address || address - r.address >= r.bytes.size()) continue;
            const auto offset = address - r.address;
            if (!found.empty() || bytes > r.bytes.size() - offset ||
                ((offset || bytes != r.bytes.size()) && !scoped_shader_table(r, address, bytes)))
                throw std::runtime_error("missing_scoped_compute_range");
            found = std::span(r.bytes).subspan(offset, bytes);
        }
    }
    if (found.empty()) throw std::runtime_error("missing_scoped_compute_range");
    return found;
}

template<size_t N>
std::array<uint32_t,N> scoped_input_words(const gpu::SubmissionCapture& capture, uint64_t address) {
    std::array<uint32_t,N> data{};
    const auto bytes = scoped_input(capture, address, sizeof(data));
    std::memcpy(data.data(), bytes.data(), bytes.size());
    return data;
}

// Only validated scalar broadcasts and dense volume stores. All reads come
// from immutable inputs. The write set rejects any alias with those inputs.
inline void stage_scoped_compute(const gpu::SubmissionCapture& capture, const ScopedDispatchState& state,
                                  ScopedWriteSet& writes) {
    using K = ScopedExtraKernel;
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_scoped_compute_layout");
    };
    const std::span<const uint32_t> words(capture.commands.words);
    require(state.offset <= words.size() && words.size() - state.offset >= 5);
    const auto p = words.subspan(state.offset, 5);
    require(p[0] == 0xc0031500 && p[4] == 0x41 && p[1] && p[2] && p[3]);
    const auto kind = decode_scoped_extra(state.code);
    const bool rgba = decode_scoped_image_store(state.code);
    if (!rgba && kind == K::unknown) throw std::runtime_error("unsupported_scoped_compute_kernel");
    const bool buffer = kind == K::buffer_x || kind == K::buffer_xyzw;
    const bool volume = kind == K::volume;
    const size_t count = volume ? 16 : buffer ? 8 : 12;
    for (size_t i = 0; i < count; ++i) require(state.present[i]);
    // COMPUTE_PGM_RSRC2: user SGPR count and group/local ID enables.
    require(state.resource2 == ((count << 1) | (buffer ? 0x80u : 0xb80u)));
    using Shape = std::array<uint32_t,3>;
    require(state.threads == (buffer ? Shape{64,1,1} : Shape{8,8,1}));
    const auto user = std::span(state.user);
    const auto input = rgba ? scoped_image_store_input(state.code, user)
                            : scoped_extra_input(state.code, user);
    require(input.has_value());
    if (buffer) {
        const uint64_t address = user[0] | (uint64_t(user[1] & 65535) << 32);
        const uint64_t records = uint64_t(p[1]) * 64;
        const uint32_t stride = user[1] >> 16;
        require(p[2] == 1 && p[3] == 1 && address && address % 4 == 0 &&
                stride && stride < 0x4000 && !(stride % 4) && user[2] == records &&
                records <= gpu::max_submission_bytes / stride && user[3] == 0x14204);
        gpu::check_resource_range(address, records * stride);
        if (kind == K::buffer_xyzw) {
            // AnyPS5 7251c7a8 SpirvRuntimeBuffer.cpp formatted stores use
            // the physical component count. Format 20 is one R32_UINT,
            // even though all four source registers were loaded.
            const auto value = scoped_input(capture, input->address, 16);
            writes.stage_strided_fill(address, records, stride, value.first(4));
            return;
        }
        require(stride == 4);
        const auto scalar = scoped_input_words<1>(capture, input->address);
        std::vector<uint32_t> data(records, scalar[0]);
        writes.stage(address, {reinterpret_cast<const uint8_t*>(data.data()), data.size() * 4});
        return;
    }
    if (rgba && (p[1] > 1 || p[2] > 1)) {
        const auto raw = scoped_input_words<4>(capture, input->address);
        const auto [address, data] = encode_dense_image(user.first(8), raw, p[1], p[2], p[3]);
        const auto rg16_width = user[3]==0xd000022c ? 1+(user[1]>>30)+((user[2]&4095)<<2) : 0;
        writes.stage_compute_image(address, data, rg16_width);
        return;
    }
    if (!volume) {
        require(p[1] == 1 && p[2] == 1 && p[3] == 1 && user[3] >> 28 == 13);
        std::array<uint32_t,4> raw{};
        if (rgba) raw = scoped_input_words<4>(capture, input->address);
        else raw[0] = scoped_input_words<1>(capture, input->address)[0];
        require(((user[1] >> 20 & 511) == 5) == !rgba);
        const auto texel = encode_scoped_texel(user.first(8), raw);
        writes.stage(texel.address, std::span(texel.data).first(texel.size));
        return;
    }
    const auto limits = scoped_input_words<4>(capture, input->address);
    require((limits[0]+7ull)/8 == p[1] && (limits[1]+7ull)/8 == p[2] && limits[2] == p[3]);
    const auto strides = scoped_input_words<3>(capture, input->address - 32);
    const auto offsets = scoped_input_words<4>(capture, input->address - 16);
    const auto data = scoped_volume_bytes(user.subspan(8,4), strides, std::span(limits).first(3));
    std::array<uint32_t,12> constants{};
    std::ranges::copy(strides, constants.begin());
    std::ranges::copy(offsets, constants.begin()+4);
    std::ranges::copy(limits, constants.begin()+8);
    const auto output = encode_volume(user, constants, scoped_input(capture, data.address, data.bytes));
    for (const auto& row : output.rows) writes.stage(row.address, row.data);
}
}
