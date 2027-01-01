#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>

namespace ps5::runtime::live_profile::scoped_detail {
struct SampleBinding {
    std::array<uint32_t,4> sampler{};
    std::array<uint32_t,8> image{};
};

// The shader loads a four-word buffer descriptor, then one complete
// sampler selected by a byte offset. Copy every result before the next
// protected read can replace the caller's scratch storage.
inline SampleBinding read_sample_binding(std::span<const uint32_t,5> user,
        uint32_t displacement, auto&& input) {
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_scoped_sample_binding");
    };
    constexpr uint64_t limit = uint64_t{1} << 48;
    auto pointer = [&](unsigned i) { return user[i] | (uint64_t(user[i+1]) << 32); };
    auto load = [&](uint64_t at, auto& value) {
        require(at && !(at & 3) && at <= limit - sizeof(value));
        const auto data = input(at,sizeof(value));
        require(data.size() == sizeof(value));
        std::memcpy(value.data(),data.data(),sizeof(value));
    };
    require(user[4] <= (UINT32_MAX >> 4) && pointer(2) && pointer(2) < limit);
    std::array<uint32_t,4> buffer;
    load(pointer(0),buffer);
    const auto address = buffer[0] | (uint64_t(buffer[1] & 65535) << 32);
    const uint64_t offset = user[4] << 4;
    const auto stride = buffer[1] >> 16;
    const auto extent = uint64_t(buffer[2]) * (stride ? stride : 1);
    require(address && stride < 0x4000 && !(buffer[3] & ~0x3007ffffu) &&
            extent <= limit-address && offset + 16 <= extent);
    SampleBinding result;
    load(address + offset,result.sampler);
    load(pointer(2) + displacement,result.image);
    return result;
}
}
