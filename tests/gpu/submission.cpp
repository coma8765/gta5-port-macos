#include "gpu/submission.hpp"

#include <algorithm>
#include <stdexcept>
#include <string_view>
#include <zlib.h>

using namespace ps5::gpu;

static void check(bool ok) {
    if (!ok) throw std::runtime_error("submission mismatch");
}

static void rejects(auto operation, std::string_view reason, std::size_t offset) {
    try {
        operation();
    } catch (const Error& e) {
        if (e.reason != reason || e.offset != offset) throw std::runtime_error(e.reason);
        return;
    }
    throw std::runtime_error("accepted malformed submission");
}

static void put(std::vector<uint8_t>& bytes, std::size_t offset, Word value) {
    for (unsigned i = 0; i < 4; ++i) bytes[offset+i] = uint8_t(value >> (8*i));
}

static void seal(std::vector<uint8_t>& bytes) {
    const auto end = bytes.size() - 4;
    put(bytes, end, crc32(0, bytes.data(), static_cast<uInt>(end)));
}

int main() {
    SubmissionCapture capture{Origin::live, 4, 7, 0x1122334455667788,
                              {0, {0x12345678, 0xffffffff}}, {8, {44}}, {12, {55}},
                              {{17, {1, 2, 3}}, {16, {255}}}};
    const auto bytes = encode_submission(capture);
    constexpr uint8_t prefix[]{'P','S','5','S', 1,0,0,0, 2,0,0,0, 4,0,0,0, 7,0,0,0,
                               0x88,0x77,0x66,0x55,0x44,0x33,0x22,0x11, 2,0,0,0};
    constexpr uint8_t crc[]{0xb2,0x3f,0x86,0x7f};
    check(bytes.size() == 116 && std::ranges::equal(std::span(bytes).first(32), prefix));
    check(std::ranges::equal(std::span(bytes).last(4), crc));
    check(decode_submission(bytes) == capture);
    check(encode_submission(decode_submission(bytes)) == bytes);
    capture.origin = Origin::generated;
    check(encode_submission(capture) != bytes && decode_submission(encode_submission(capture)) == capture);

    auto bad = bytes;
    for (auto at : {8, 20, 44, 96, 111, 115}) {
        bad[at] ^= 1;
        rejects([&]{ decode_submission(bad); }, "submission_crc_mismatch", 112);
        bad = bytes;
    }
    auto change = [&](unsigned at, Word value, std::string_view reason, unsigned offset) {
        bad = bytes;
        put(bad, at, value);
        seal(bad);
        rejects([&]{ decode_submission(bad); }, reason, offset);
    };
    change(0, 0x47355350, "invalid_submission_magic", 0);
    change(4, 2, "unsupported_submission_version", 4);
    change(8, 3, "invalid_submission_origin", 8);
    change(12, 0, "invalid_submission_queue", 12);
    change(16, 0, "invalid_submission_sequence", 16);
    change(28, UINT32_MAX, "invalid_submission_resource_count", 28);
    change(40, UINT32_MAX, "invalid_submission_word_count", 40);
    change(52, 4, "overlapping_submission_buffers", 52);
    change(68, 13, "unaligned_submission_buffer", 68);
    change(84, 14, "overlapping_submission_buffers", 84);
    change(92, UINT32_MAX, "truncated_submission", 112);
    change(99, 19, "overlapping_submission_buffers", 99);
    change(28, 1, "trailing_submission_data", 99);
    for (std::size_t i = 0; i < 112; ++i) {
        bad = bytes;
        bad.resize(i + 4);
        seal(bad);
        rejects([&]{ decode_submission(bad); }, "truncated_submission", i < 32 ? i+4 : i);
    }

    capture.resources.clear();
    capture.fragment = {};
    capture.vertex = {};
    check(decode_submission(encode_submission(capture)) == capture);
    auto encode = [&]{ encode_submission(capture); };
    capture.submit_pc = 0;
    rejects(encode, "invalid_submission_pc", 20);
    capture.submit_pc = 1;
    capture.vertex.address = 4;
    rejects(encode, "empty_submission_buffer", 52);
    capture.vertex = {};
    capture.commands.words.clear();
    rejects(encode, "empty_submission_buffer", 32);
    rejects([]{ validate_ranges({0, 3}, {}, {}, {}); }, "unaligned_submission_buffer", 32);

    capture.commands.words.resize(max_submission_words + 1);
    rejects(encode, "invalid_submission_word_count", 40);
    capture.commands.words.resize(max_submission_words);
    for (std::size_t i = 0; i < max_submission_resources; ++i)
        capture.resources.push_back({UINT64_MAX - i, {0}});
    check(decode_submission(encode_submission(capture)) == capture);
    capture.resources.push_back({});
    rejects(encode, "invalid_submission_resource_count", 28);
    capture.commands.words.resize(1);
    capture.resources.resize(1);
    capture.resources.front().bytes.clear();
    rejects(encode, "empty_submission_buffer", 72);
    capture.resources.front().bytes.resize(2);
    rejects(encode, "submission_address_overflow", 72);
    capture.resources.front().address = 4;
    capture.resources.front().bytes.resize(max_submission_bytes - 88);
    bad = encode_submission(capture);
    check(bad.size() == max_submission_bytes && decode_submission(bad) == capture);
    bad.push_back(0);
    rejects([&]{ decode_submission(bad); }, "submission_too_large", max_submission_bytes);
    capture.resources.front().bytes.push_back(0);
    rejects(encode, "submission_too_large", 80);
}
