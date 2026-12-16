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

void test_stream() {
    constexpr Address base = 0x1234fffffff0;
    auto words = descriptors(base);
    words[2] = words[6] = 76800;
    words[3] = 0x0004dfac;
    words[7] = 0x00038fac;
    auto raw = std::bit_cast<std::array<uint8_t, 32>>(words);
    std::array<uint8_t, 800> vertices{};
    Snapshot resources[]{{base, vertices}, {table, raw}};
    auto read = [&]{ return resolve_vertex_attributes(words, resources, 24); };
    const auto view = read();
    if (view.address != base || view.stride != 32 || view.records != 24 ||
        view.bytes.size() != 768 || view.bytes.data() != vertices.data())
        throw std::runtime_error("stream capacity escaped active range");
    reject([&]{ resolve_vertex_views(table, resources); }, "invalid_vertex_shape");
    reject([&]{ resolve_vertex_attributes(words, resources, 76800); }, "invalid_vertex_shape");
    resources[0].data = std::span(vertices).first(767);
    reject(read, "missing_range");
    resources[0].data = std::span(vertices).first(768);
    words[0] = 0xfffffd00;
    words[4] = 0xfffffd10;
    words[1] = words[5] = 0x0020ffff;
    reject(read, "buffer_overflow");
}

void test_stream_tail() {
    // Adding the active offset crosses the low word of both V# addresses.
    constexpr Address base = 0x1234ffffff00;
    constexpr Address first = base + 24 * 32;
    auto words = descriptors(base);
    words[2] = words[6] = 76800;
    words[3] = 0x0004dfac;
    words[7] = 0x00038fac;
    std::array<uint8_t, 36 * 32> vertices{};
    vertices[768] = 0x63;
    vertices.back() = 0xec;
    Snapshot resources[]{{base, vertices}};
    auto read = [&]{ return resolve_vertex_attributes(words, resources, 12, 24); };
    const auto tail = read();
    if (tail.address != first || tail.stride != 32 || tail.records != 12 ||
        tail.bytes.size() != 384 || tail.bytes.data() != vertices.data() + 768 ||
        tail.bytes.front() != 0x63 || tail.bytes.back() != 0xec)
        throw std::runtime_error("stream base not applied exactly once");

    // Inactive prefix and suffix may both be absent. Active bytes still
    // require a unique backing snapshot and exact advertised capacity.
    resources[0] = {first, std::span(vertices).last(384)};
    if (read().bytes.data() != tail.bytes.data()) throw std::runtime_error("missing tail");
    for (Word index : {2, 6}) {
        words[index] = 36;
        reject(read, "invalid_vertex_shape");
        words[index] = 76800;
    }
    for (Word start : {0u, 23u, 25u, 76800u, UINT32_MAX})
        reject([&]{ resolve_vertex_attributes(words, resources, 12, start); }, "invalid_vertex_shape");
    for (Word count : {3, 6, 24, 36})
        reject([&]{ resolve_vertex_attributes(words, resources, count, 24); }, "invalid_vertex_shape");
    Snapshot alias[]{resources[0], {first + 383, std::span(vertices).last(1)}};
    reject([&]{ resolve_vertex_attributes(words, alias, 12, 24); }, "overlapping_snapshot");
    resources[0].data = tail.bytes.first(383);
    reject(read, "missing_range");
    words[1] = words[5] = 0x0020ffff;
    reject(read, "buffer_overflow");
}

void test_restored_stream() {
    constexpr Address base = 0x1234ffffff00;
    constexpr Address start = base + 36 * 32;
    auto words = descriptors(base);
    words[2] = words[6] = 76800;
    words[3] = 0x0004dfac;
    words[7] = 0x00038fac;
    std::array<uint8_t, 948 * 32> vertices{};
    Snapshot resources[]{{start, vertices}};
    auto read = [&](Word count, Word first) {
        return resolve_vertex_attributes(words, resources, count, first);
    };
    const auto view = read(948, 36);
    if (!ordered_draw_range(948, 36) || view.address != start || view.records != 948 ||
        view.bytes.size() != vertices.size() || view.bytes.data() != vertices.data())
        throw std::runtime_error("wrong restored vertex range");
    for (Word first : {0u, 35u, 37u, UINT32_MAX})
        reject([&]{ read(948, first); }, "invalid_vertex_shape");
    for (Word count : {144u, 947u, 949u, UINT32_MAX})
        reject([&]{ read(count, 36); }, "invalid_vertex_shape");
    resources[0].data = std::span(vertices).first(vertices.size() - 1);
    reject([&]{ read(948, 36); }, "missing_range");
}

void test_attributes() {
    constexpr Address base = 0xabba00000010;
    auto words = descriptors(base);
    words[3] = 0x0004dfac;
    words[7] = 0x00038fac;
    std::array<uint8_t, 32> raw{};
    std::array<uint8_t, 192> vertices{};
    std::array<uint8_t, 120> expected{};
    for (unsigned i = 0; i < 6; ++i) {
        // Preserve signed zero, NaN payloads, denormals and distinct RGBA bytes.
        const std::array<Word, 5> record{0x80000000, 0x7fc00000u + i, 1 + i, 0x3f800000, 0xff7f0000u + i};
        const auto data = std::bit_cast<std::array<uint8_t, 20>>(record);
        std::ranges::copy(data, expected.begin() + i * 20);
        std::ranges::copy(data, vertices.begin() + i * 32);
        std::fill_n(vertices.begin() + i * 32 + 20, 12, 0xbd);
    }
    Snapshot resources[]{{base, vertices}, {table, raw}};
    auto read = [&](const auto& d) {
        raw = std::bit_cast<decltype(raw)>(d);
        return resolve_vertex_views(table, resources).attributes();
    };
    if (read(words) != expected) throw std::runtime_error("wrong packed vertex attributes");
    const auto direct = resolve_vertex_attributes(words, std::span(resources).first(1));
    if (direct.address != base || direct.stride != 32 || direct.records != 6 ||
        direct.bytes.size() != 192 || direct.bytes.data() != vertices.data())
        throw std::runtime_error("wrong direct SH range");
    reject([&]{ resolve_vertex_attributes(std::span(words).first(7), resources); },
           "invalid_vertex_descriptors");
    auto malformed = words;
    malformed[6] = 5;
    reject([&]{ resolve_vertex_attributes(malformed, resources); }, "invalid_vertex_shape");
    reject([&]{ read(descriptors(base)); }, "unsupported_vertex_control");
    for (unsigned i : {1, 5, 3, 7}) {
        for (Word bit = i % 4 == 1 ? 0x40000000u : 1; bit; bit <<= 1) {
            auto changed = words;
            changed[i] ^= bit;
            reject([&]{ read(changed); }, "unsupported_vertex_control");
            reject([&]{ resolve_vertex_attributes(changed, resources); }, "unsupported_vertex_control");
        }
    }
    words[0] += 2;
    words[4] += 2;
    resources[0].address += 2;
    reject([&]{ read(words); }, "unaligned_buffer");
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
    test_attributes();
    test_stream();
    test_stream_tail();
    test_restored_stream();
}
