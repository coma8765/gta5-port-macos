#include "gpu/capture.hpp"

#include <zlib.h>

namespace ps5::gpu {
namespace {
constexpr Word magic = 0x47355350; // PS5G, little endian
constexpr Word version = 1;
constexpr std::size_t header_bytes = 16, draw_bytes = 192, crc_bytes = 4;

static_assert(header_bytes + max_capture_draws * draw_bytes + crc_bytes == max_capture_bytes);

std::size_t capture_size(Word queue, std::size_t count) {
    if (!queue) throw Error{"invalid_capture_queue", 8};
    if (!count || count > max_capture_draws) throw Error{"invalid_capture_count", 12};
    return header_bytes + count * draw_bytes + crc_bytes;
}

Word checksum(std::span<const uint8_t> bytes) {
    return crc32(0, bytes.data(), static_cast<uInt>(bytes.size()));
}

void append(std::vector<uint8_t>& bytes, Word value) {
    for (unsigned i = 0; i < 4; ++i) bytes.push_back(uint8_t(value >> (8*i)));
}

void append64(std::vector<uint8_t>& bytes, uint64_t value) {
    append(bytes, Word(value));
    append(bytes, Word(value >> 32));
}

struct Reader {
    std::span<const uint8_t> bytes;
    std::size_t offset = 0;

    Word word() {
        if (bytes.size() - offset < 4) throw Error{"truncated_capture", bytes.size()};
        Word result = 0;
        for (unsigned i = 0; i < 4; ++i) result |= Word(bytes[offset++]) << (8*i);
        return result;
    }

    uint64_t wide() {
        const auto low = word();
        return low | (uint64_t(word()) << 32);
    }
};
}

std::vector<uint8_t> encode_capture(const Capture& capture) {
    std::vector<uint8_t> bytes;
    bytes.reserve(capture_size(capture.queue_id, capture.draws.size()));
    append(bytes, magic);
    append(bytes, version);
    append(bytes, capture.queue_id);
    append(bytes, Word(capture.draws.size()));
    for (const auto& draw : capture.draws) {
        append64(bytes, draw.submit_pc);
        append64(bytes, draw.flip_pc);
        append64(bytes, draw.commands_address);
        append64(bytes, draw.shader_address);
        append64(bytes, draw.texture_address);
        for (auto value : draw.commands) append(bytes, value);
        for (auto value : draw.shader) append(bytes, value);
        bytes.insert(bytes.end(), draw.texture.begin(), draw.texture.end());
        append64(bytes, draw.texture_version);
        for (auto event : draw.sync) {
            append(bytes, Word(event.kind));
            append(bytes, event.fence);
        }
    }
    append(bytes, checksum(bytes));
    return bytes;
}

Capture decode_capture(std::span<const uint8_t> bytes) {
    Reader in{bytes};
    if (in.word() != magic) throw Error{"invalid_capture_magic", 0};
    if (in.word() != version) throw Error{"unsupported_capture_version", 4};
    Capture capture;
    capture.queue_id = in.word();
    const auto count = in.word();
    const auto size = capture_size(capture.queue_id, count);
    if (bytes.size() < size) throw Error{"truncated_capture", bytes.size()};
    if (bytes.size() > size) throw Error{"trailing_capture_data", size};
    const auto end = size - crc_bytes;
    if (checksum(bytes.first(end)) != Reader{bytes, end}.word())
        throw Error{"capture_crc_mismatch", end};

    capture.draws.resize(count);
    for (auto& draw : capture.draws) {
        draw.submit_pc = in.wide();
        draw.flip_pc = in.wide();
        draw.commands_address = in.wide();
        draw.shader_address = in.wide();
        draw.texture_address = in.wide();
        for (auto& value : draw.commands) value = in.word();
        for (auto& value : draw.shader) value = in.word();
        for (auto& value : draw.texture) value = bytes[in.offset++];
        draw.texture_version = in.wide();
        for (auto& event : draw.sync) event = {SyncKind(in.word()), in.word()};
    }
    return capture;
}
}
