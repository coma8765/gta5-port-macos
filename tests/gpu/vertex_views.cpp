#include "gpu/vertex_views.hpp"

#include <bit>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

namespace {
constexpr Address table = 0x3003fce00;

void reject(auto run, std::string_view reason) {
    try {
        run();
    } catch (const Error& e) {
        if (e.reason == reason && e.stage && std::string_view(e.stage) == "resource") return;
        throw;
    }
    throw std::runtime_error("unsupported interleaved vertex views accepted");
}

std::array<Word, 8> descriptors(Address base) {
    auto high = [](Address value){ return Word(value >> 32) | 0x00200000; };
    return {Word(base), high(base), 6, 0x01014fac,
            Word(base + 16), high(base + 16), 6, 0x01014fac};
}

void test_records(Address base) {
    auto words = descriptors(base);
    using Table = std::array<uint8_t, 32>;
    Table raw = std::bit_cast<Table>(words);
    std::array<uint8_t, 192> vertices;
    for (unsigned i = 0; i < vertices.size(); ++i) vertices[i] = uint8_t(i);
    Snapshot resources[]{{base, vertices}, {table, raw}};
    auto read = [&]{ return resolve_vertex_views(table, resources); };
    const auto pair = read();
    if (pair.address != base || pair.bytes.size() != 192 || pair.bytes.data() != vertices.data())
        throw std::runtime_error("wrong interleaved backing");
    for (unsigned half : {0, 1}) {
        const auto packed = pair.xyuv(half);
        for (unsigned i = 0; i < 96; ++i)
            if (packed[i] != 32 * (i / 16) + half * 16 + i % 16)
                throw std::runtime_error("packed vertex record mismatch");
    }
    reject([&]{ pair.xyuv(2); }, "invalid_vertex_view");

    // Shape inspection does not imply a format. Preserve unknown cache,
    // swizzle and control bits, and require exact controls for a raw fetch.
    words[1] |= 0xc0000000;
    words[7] = 0xdeadcafe;
    raw = std::bit_cast<Table>(words);
    const auto opaque = read();
    raw.fill(0);
    if (std::bit_cast<decltype(words)>(opaque.words) != words)
        throw std::runtime_error("lost descriptor bits");
    for (unsigned half : {0, 1})
        reject([&]{ opaque.xyuv(half); }, "unsupported_vertex_control");
}

void test_bounds() {
    constexpr Address base = 0x123456781010;
    std::array<uint8_t, 34> raw{};
    std::array<uint8_t, 208> vertices{};
    Snapshot resources[]{{base - 16, vertices}, {table, std::span(raw).first(32)}};
    auto read = [&](std::array<Word, 8> words) {
        const auto bytes = std::bit_cast<std::array<uint8_t, 32>>(words);
        std::ranges::copy(bytes, raw.begin());
        return resolve_vertex_views(table, resources);
    };
    const auto valid = descriptors(base);
    if (read(valid).bytes.data() != vertices.data() + 16)
        throw std::runtime_error("missing vertex subrange");
    for (unsigned i : {0, 1, 2, 4, 5, 6}) {
        auto changed = valid;
        changed[i] ^= (i % 4 == 1 ? 0x10000u : 1u);
        reject([&]{ read(changed); }, "invalid_vertex_shape");
    }
    auto unaligned = read(descriptors(base - 1));
    reject([&]{ unaligned.xyuv(0); }, "unaligned_buffer");
    for (Word bit = 1; bit; bit <<= 1) {
        auto controls = valid;
        controls[7] ^= bit;
        const auto observed = read(controls);
        reject([&]{ observed.xyuv(1); }, "unsupported_vertex_control");
    }
    auto changed = valid;
    changed[5] ^= 1;
    reject([&]{ read(changed); }, "invalid_vertex_shape");
    reject([&]{ read(descriptors(0)); }, "invalid_vertex_shape");
    reject([&]{ read(descriptors((Address{1} << 48) - 188)); }, "buffer_overflow");
    resources[0].data = std::span(vertices).first(207);
    reject([&]{ read(valid); }, "missing_range");
    resources[0].data = vertices;
    resources[1].data = std::span(raw).first(31);
    reject([&]{ read(valid); }, "missing_range");
    resources[1].data = raw;
    reject([&]{ read(valid); }, "invalid_vertex_descriptors");
    resources[1].address = table - 1;
    reject([&]{ read(valid); }, "invalid_vertex_descriptors");
    resources[1] = {table, std::span(raw).first(32)};
    for (Address alias : {table + 31, base + 191}) {
        Snapshot overlapping[]{resources[0], resources[1], {alias, raw}};
        reject([&]{ resolve_vertex_views(table, overlapping); }, "overlapping_snapshot");
    }
    reject([&]{ resolve_vertex_views((Address{1} << 48) - 16, resources); }, "buffer_overflow");
}
}

int main() {
    test_records(0x1234fffffff0); // The second address carries into the high word.
    test_records((Address{1} << 48) - 192);
    test_bounds();
}
