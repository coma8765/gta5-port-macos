#include "gpu/scalar_views.hpp"

#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

namespace {
constexpr Address base = 0x2345fffffff0;
constexpr std::array<Word, 4> descriptor(Address address, Word count) {
    return {Word(address), 0x00100000 | Word(address >> 32), count, 0x0004dfac};
}

void check(bool ok) {
    if (!ok) throw std::runtime_error("scalar load mismatch");
}

void reject(auto operation, std::string_view reason, std::size_t word) {
    try {
        operation();
    } catch (const Error& e) {
        check(e.reason == reason && e.offset == word && e.stage && std::string_view(e.stage) == "resource");
        return;
    }
    throw std::runtime_error("invalid scalar load accepted");
}

void selected_loads() {
    // Synthetic S_BUFFER_LOAD_DWORDX2 from s[16:19] and DWORD from s[12:15].
    // Only the eight and four selected bytes exist, in reverse address order.
    constexpr Address small = 0x5004;
    const Float4Buffer scale(descriptor(small, 1), 1);
    auto words = descriptor(base, 91);
    const Float4Buffer phase(words, 91);
    words.fill(0);
    check(phase.address() == base && phase.records() == 91);
    check(phase.load_address<1>(0x570) == 0x234600000560);
    std::array<uint8_t, 8> factors{0, 0, 0, 0x80, 0x45, 0x23, 0xc1, 0x7f};
    std::array<uint8_t, 4> scalar{0xde, 0xad, 0xbe, 0xef};
    Snapshot resources[]{{base + 0x570, scalar}, {small, factors}};
    const auto pair = scale.load<2>(0, resources);
    factors.fill(0);
    check(pair == std::array<Word, 2>{0x80000000, 0x7fc12345}); // -0, NaN payload
    check(phase.load<1>(0x570, resources)[0] == 0xefbeadde);
    reject([&]{ phase.load<1>(0x574, resources); }, "missing_range", 0);
    reject([&]{ phase.load<2>(0x570, resources); }, "missing_range", 0);
    resources[0].data = std::span(scalar).first(3);
    reject([&]{ phase.load<1>(0x570, resources); }, "missing_range", 0);

    // An unaligned snapshot origin is fine when the selected address is aligned.
    std::array<uint8_t, 67> block{};
    block[3] = 0x23;
    block[66] = 0x45;
    Snapshot interior[]{{base + 1, block}};
    check(phase.load<4>(4, interior)[0] == 0x23);
    check(phase.load<8>(4, interior)[0] == 0x23);
    check(phase.load<16>(4, interior)[15] == 0x45000000);

    Snapshot split[]{{small, scalar}, {small + 4, scalar}};
    reject([&]{ scale.load<2>(0, split); }, "missing_range", 0);
    split[0].data = factors;
    reject([&]{ scale.load<2>(0, split); }, "overlapping_snapshot", 0);
    split[1].address = UINT64_MAX;
    reject([&]{ scale.load<2>(0, split); }, "range_overflow", 0);
}

void bounds() {
    constexpr Address limit = Address{1} << 48;
    const Float4Buffer last(descriptor(limit - 16, 1), 1);
    check(last.load_address<1>(12) == limit - 4);
    check(last.load_address<4>(0) == limit - 16);
    reject([&]{ last.load_address<2>(12); }, "buffer_bounds", 2);
    reject([&]{ last.load_address<1>(16); }, "buffer_bounds", 2);
    reject([&]{ last.load_address<1>(UINT64_MAX - 3); }, "buffer_bounds", 2);
    reject([&]{ last.load_address<1>(2); }, "unaligned_buffer", 0);
    // A fitting first load must not conceal an overflowing descriptor.
    reject([&]{ Float4Buffer(descriptor(limit - 16, 2), 2); }, "buffer_overflow", 0);
    reject([&]{ Float4Buffer(descriptor(limit - 16, 0x10000001), 0x10000001); }, "buffer_overflow", 0);
    reject([&]{ Float4Buffer(descriptor(base + 1, 1), 1); }, "unaligned_buffer", 0);
    reject([&]{ Float4Buffer(descriptor(0, 1), 1); }, "invalid_buffer_descriptor", 0);
    reject([&]{ Float4Buffer(descriptor(base, 0), 0); }, "buffer_bounds", 2);
    reject([&]{ Float4Buffer(descriptor(base, 90), 91); }, "buffer_bounds", 2);
    reject([&]{ Float4Buffer(descriptor(base, 92), 91); }, "buffer_bounds", 2);
    auto d = descriptor(base, 1);
    reject([&]{ Float4Buffer(std::span(d).first(3), 1); }, "invalid_buffer_descriptor", 3);
    reject([&]{ Float4Buffer(std::array<Word, 5>{}, 1); }, "invalid_buffer_descriptor", 4);
    for (Word bit = 1u << 16; bit; bit <<= 1) {
        d[1] ^= bit;
        reject([&]{ Float4Buffer(d, 1); }, "unsupported_buffer_stride", 1);
        d[1] ^= bit;
    }
    for (Word bit = 1; bit; bit <<= 1) {
        d[3] ^= bit;
        reject([&]{ Float4Buffer(d, 1); }, "unsupported_buffer_control", 3);
        d[3] ^= bit;
    }
}
}

int main() {
    selected_loads();
    bounds();
}
