#include "gpu/indexed_attributes.hpp"

#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;
namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("indexed attribute mismatch");
}

constexpr Address uniform = 0x123400010000, table = 0x2345fffffff0, metadata = 0x345600020000;
constexpr Address descriptor = table + 5 * 16, stream = 0x4567ffffffc0;
constexpr Address selected = stream + 2 * 40;
constexpr std::size_t bytes = 8 * 40;

struct Fixture {
    std::array<Word, 8> user{Word(uniform), 0x00101234, 4, 0x4dfac,
                             Word(table), Word(table >> 32), Word(metadata), Word(metadata >> 32)};
    std::array<Word, 6> indices{7, 2, 9, 7, 4, 2};
    // Shared stream 5. Float4, float2, float2 and normalized RGBA8.
    std::array<Word, 4> attributes{0x26e5, 0x42025, 0x62025, 0x81c65};
    std::array<Word, 4> vertex{Word(stream), 0x00284567, 10, 0x5204};
    std::array<uint8_t, bytes> scratch{};
    Address truncate{};
    size_t calls{};

    AttributeMetadata policy = AttributeMetadata::strict;

    IndexedAttributes resolve() {
        calls = 0;
        return resolve_indexed_attributes(user, indices, [&](Address address, size_t size) {
            constexpr Address addresses[]{metadata, descriptor, uniform, selected};
            constexpr size_t sizes[]{16, 16, 64, bytes};
            check(calls < 4 && address == addresses[calls] && size == sizes[calls]);
            ++calls;
            // Each fetch clobbers every previously returned span.
            scratch.fill(0xa5);
            if (address == metadata) std::memcpy(scratch.data(), attributes.data(), size);
            if (address == descriptor) std::memcpy(scratch.data(), vertex.data(), size);
            return std::span<const uint8_t>(scratch).first(size - (address == truncate));
        }, policy);
    }

    void reject(std::string_view reason, Address address, size_t expected_calls, size_t offset = 0) {
        try { (void)resolve(); }
        catch (const Error& error) {
            check(error.reason == reason && error.address == address && error.offset == offset);
            check(calls == expected_calls);
            return;
        }
        throw std::runtime_error("invalid indexed attributes accepted");
    }
};
}

int main() try {
    Fixture fixture;
    const auto result = fixture.resolve();
    check(fixture.calls == 4 && result.first == 2 && result.last == 9);
    check(result.uniform == uniform && result.metadata == metadata && result.table == table);
    check(result.stream == stream && result.stride == 40 && result.capacity == 10);
    check(result.selected_address == selected && result.selected_bytes == bytes);
    check(result.offsets == std::array<Word, 4>{0, 16, 24, 32});

    Fixture padded;
    for (size_t i = 0; i < padded.attributes.size(); ++i)
        padded.attributes[i] |= (0xf8000000u << i);
    padded.reject("invalid_attribute_metadata", metadata, 1);
    padded.policy = AttributeMetadata::scoped_padding;
    const auto scoped = padded.resolve();
    check(padded.calls == 4 && scoped.offsets == result.offsets && scoped.stream == result.stream &&
          scoped.selected_address == selected && scoped.selected_bytes == bytes);
    for (const Word capacity : {0u, 9u}) {
        Fixture invalid;
        invalid.vertex[2] = capacity;
        invalid.reject("invalid_attribute_stream", descriptor, 2);
    }
    for (const Word bit : {0u, 5u, 7u, 14u, 26u, 31u}) {
        Fixture invalid;
        invalid.attributes[2] ^= Word{1} << bit;
        invalid.reject("invalid_attribute_metadata", metadata, 1, 2);
        if (bit <= 26) {
            invalid.policy = AttributeMetadata::scoped_padding;
            invalid.attributes[2] |= 0xf8000000u;
            invalid.reject("invalid_attribute_metadata", metadata, 1, 2);
        }
    }
    size_t calls = 0;
    for (const auto address : {metadata, descriptor, uniform, selected}) {
        Fixture missing;
        missing.truncate = address;
        missing.reject("missing_range", address, ++calls);
    }
    fixture.user[3] ^= 1;
    fixture.reject("invalid_attribute_uniform", 0, 0);
} catch (const Error& error) {
    throw std::runtime_error(error.reason);
}
