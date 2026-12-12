#include "gpu/capture.hpp"

#include <algorithm>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

static void check(bool ok) {
    if (!ok) throw std::runtime_error("synthetic capture mismatch");
}

static void rejects(auto operation, std::string_view reason, std::size_t offset) {
    try {
        operation();
    } catch (const Error& e) {
        check(e.reason == reason && e.offset == offset);
        return;
    }
    throw std::runtime_error("accepted malformed synthetic capture");
}

int main() {
    Capture capture{0x12345678, {}};
    rejects([&]{ encode_capture(capture); }, "invalid_capture_count", 12);
    CapturedDraw first{0x1122334455667788, 2, 3, 4, 5, {6}, {7}, {8}, 0x100000009,
                       {{{SyncKind::submit, 10}, {SyncKind::complete, 10},
                         {SyncKind::flip, 10}, {SyncKind::discard, 10}}}};
    capture.draws.push_back(first);
    auto second = first;
    second.texture.back() = 255;
    second.sync.back().kind = SyncKind::presented;
    capture.draws.push_back(second);

    auto bytes = encode_capture(capture);
    constexpr uint8_t prefix[]{'P','S','5','G', 1,0,0,0, 0x78,0x56,0x34,0x12, 2,0,0,0,
                               0x88,0x77,0x66,0x55,0x44,0x33,0x22,0x11};
    check(bytes.size() == 404 && std::ranges::equal(std::span(bytes).first(24), prefix));
    check(bytes[56] == 6 && bytes[128] == 7 && bytes[152] == 8 && bytes[168] == 9 &&
          bytes[172] == 1 && bytes[176] == 1 && bytes[180] == 10 && bytes[392] == 5);
    constexpr uint8_t crc[]{0x77, 0xb, 0x12, 0xe4};
    check(std::ranges::equal(std::span(bytes).last(4), crc));
    check(decode_capture(bytes) == capture);
    check(encode_capture(decode_capture(bytes)) == bytes);

    for (std::size_t i = 0; i < bytes.size(); ++i)
        rejects([&]{ decode_capture(std::span(bytes).first(i)); }, "truncated_capture", i);
    auto corrupt = [&](unsigned at, std::string_view reason, unsigned offset) {
        auto bad = bytes;
        bad[at] ^= 0xff;
        rejects([&]{ decode_capture(bad); }, reason, offset);
    };
    corrupt(0, "invalid_capture_magic", 0);
    corrupt(4, "unsupported_capture_version", 4);
    corrupt(15, "invalid_capture_count", 12);
    for (auto at : {8, 16, 152, 399, 403}) corrupt(at, "capture_crc_mismatch", 400);
    bytes.push_back(0);
    rejects([&]{ decode_capture(bytes); }, "trailing_capture_data", 404);
    bytes[12] = 0;
    rejects([&]{ decode_capture(bytes); }, "invalid_capture_count", 12);
    std::fill_n(bytes.begin()+8, 4, 0);
    rejects([&]{ decode_capture(bytes); }, "invalid_capture_queue", 8);

    capture.queue_id = 0;
    rejects([&]{ encode_capture(capture); }, "invalid_capture_queue", 8);
    capture.queue_id = 1;
    capture.draws.resize(max_capture_draws, first);
    check(decode_capture(encode_capture(capture)) == capture);
    capture.draws.push_back(first);
    rejects([&]{ encode_capture(capture); }, "invalid_capture_count", 12);
}
