#include "runtime/bounded.hpp"

#include <string_view>
#include <stdexcept>

using namespace ps5::gpu;
using namespace ps5::runtime;

namespace {
void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

SubmissionCapture valid_capture() {
    SubmissionCapture capture;
    capture.origin = Origin::live;
    capture.queue_id = 7;
    capture.sequence = 9;
    capture.submit_pc = 0x4000;
    capture.commands.address = 0x100000;
    capture.commands.words = {
        0xc0001200, 0,
        0xc004105c, 1, 0, 1, 0, 0,
        0xc0012d00, 7, 2,
    };
    return capture;
}

void test_dynamic_metadata_is_not_render_success() {
    const auto capture = valid_capture();
    const auto metadata = decode_dynamic_frame_metadata(capture);
    require(metadata.decoded && metadata.frame, "metadata did not decode");
    require(metadata.queue_id == 7 && metadata.sequence == 9, "metadata identity");
    require(metadata.draws == 1 && metadata.dispatches == 0, "metadata counts");
    require(!metadata.accepted && !metadata.rendered && !metadata.presented,
            "metadata implied success");
}

void test_malformed_frame_does_not_mutate_capture() {
    auto capture = valid_capture();
    capture.commands.words.insert(capture.commands.words.end(),
                                  {0xc0021018, 1, 2, 1});
    const auto before = capture;
    bool rejected = false;
    try {
        (void)decode_dynamic_frame_metadata(capture);
    } catch (const Error& error) {
        rejected = error.reason == std::string_view("invalid_rendering_wait");
    }
    require(rejected && capture == before, "malformed frame was not transactional");
}

void test_routing_keeps_status_domains_separate() {
    const auto capture = valid_capture();
    const auto rejected = route_dynamic_frame_metadata(
        capture, false, "unverified_dynamic_provenance", "invalid_primitive_dimensions");
    require(!rejected.decoded && rejected.reason == std::string_view("unverified_dynamic_provenance"),
            "authority failure became decoded metadata");
    const auto arithmetic = route_dynamic_frame_metadata(
        capture, true, nullptr, "invalid_primitive_dimensions");
    require(arithmetic.decoded && arithmetic.geometry_reason ==
                std::string_view("invalid_primitive_dimensions") &&
                !arithmetic.accepted && !arithmetic.rendered && !arithmetic.presented,
            "geometry status was not separated from metadata decode");
}

void test_production_publication_is_transactional() {
    Result result;
    const auto capture = valid_capture();
    publish_dynamic_frame_metadata(result, capture, false,
                                   "unverified_dynamic_provenance", nullptr);
    require(result.dynamic_frame && !result.dynamic_frame->decoded,
            "authority failure was published as decoded");
    publish_dynamic_frame_metadata(result, capture, true, nullptr,
                                   "invalid_primitive_dimensions");
    require(result.dynamic_frame && result.dynamic_frame->decoded &&
                result.dynamic_frame->geometry_reason ==
                    std::string_view("invalid_primitive_dimensions"),
            "verified metadata publication lost geometry status");
    auto malformed = capture;
    malformed.commands.words.insert(malformed.commands.words.end(),
                                    {0xc0021018, 1, 2, 1});
    publish_dynamic_frame_metadata(result, malformed, true, nullptr, nullptr);
    require(result.dynamic_frame && !result.dynamic_frame->decoded &&
                result.dynamic_frame->reason == std::string_view("invalid_rendering_wait") &&
                result.graphics_error,
            "malformed publication was not rejected transactionally");
    publish_dynamic_frame_metadata(result, capture, true, nullptr, nullptr);
    require(result.dynamic_frame && result.dynamic_frame->decoded &&
                !result.graphics_error,
            "successful reuse retained stale graphics error");
}

void test_release_dispatch_indirect_wait_metadata() {
    auto capture = valid_capture();
    constexpr Address table = 0x200000;
    const std::array<Word, 2> table_words{0x24a, 3};
    capture.resources.push_back({
        table, std::vector<uint8_t>(reinterpret_cast<const uint8_t*>(table_words.data()),
                                    reinterpret_cast<const uint8_t*>(table_words.data()) + sizeof(table_words))});
    capture.commands.words.resize(8);
    capture.commands.words.insert(capture.commands.words.end(), {
        0xc0064900, 0x0422062f, 0x41030000, 0x56789ab8, 0x1234,
        0x55667788, 0x11223344, 0x01234567,
        0xc0036400, Word(table), Word(table >> 32), 0x80000000, 1,
        0xc0031500, 64, 1, 1, 0x61,
        0xc0021018, 0x12345678, 7, 0});
    const auto metadata = decode_dynamic_frame_metadata(capture);
    require(metadata.decoded && metadata.dispatches == 1 && metadata.draws == 0 &&
                metadata.frame && metadata.frame->rendering_wait && metadata.events == 2,
            "release/dispatch/indirect/wait metadata incomplete");
}
} // namespace

int main() {
    test_dynamic_metadata_is_not_render_success();
    test_malformed_frame_does_not_mutate_capture();
    test_routing_keeps_status_domains_separate();
    test_production_publication_is_transactional();
    test_release_dispatch_indirect_wait_metadata();
    return 0;
}
