#include "runtime/draw_timeline.hpp"
#include <stdexcept>

using namespace ps5::runtime;

void check(bool ok) {
    if (!ok) throw std::runtime_error("draw timeline check failed");
}

int main() {
    check(!DrawTimeline::requested(nullptr) && !DrawTimeline::requested("0") &&
          !DrawTimeline::requested("10") && DrawTimeline::requested("1"));
    constexpr uint64_t base = 64, top = 100000;
    constexpr uint32_t draw = 0xc0012d00;
    std::optional<DynamicCaptureBaseline> baseline{DynamicCaptureBaseline{
        1, 2, base, top, base + 16, {0xc0021000, draw, 6, 2}}};
    ps5::gpu::WordBuffer commands{base, {0xc0021000, draw, 6, 2, draw, 6, 2, draw, 9, 2}};
    DrawTimeline trace;
    auto record = [&](uint64_t offset, uint32_t count) {
        const auto packet = base + offset;
        trace.commit({1, 2, base, top, packet + 12, packet, packet + 12, count}, DrawTimeline::now());
    };
    auto match = [&] { return trace.match(commands, 2, baseline); };
    trace.activate(*baseline);
    record(16, 6);
    record(28, 9);
    check(!match().complete);
    trace.submit();
    check(match().complete && match().matched == 2 && match().total == 2);
    // Late work, queue delay and time spent outside the guest engine are excluded.
    using namespace std::chrono;
    DrawTimeline timed;
    timed.activate(*baseline);
    timed.commit({1, 2, base, top, base+28, base+16, base+28, 6}, DrawTimeline::now());
    const auto start = steady_clock::now();
    const auto origin = duration_cast<nanoseconds>(start.time_since_epoch()).count();
    timed.ran(start+10ns, start+20ns);
    timed.ran(start+30ns, start+40ns);
    timed.submit(origin+50);
    timed.overlap(origin+15, origin+33);
    timed.overlap(origin+36, origin+51);
    check(timed.planning.overlap_ns == 8 && timed.planning.overlapping == 1);
    timed.reset();
    timed.submit(origin+50);
    timed.overlap(origin, origin+50);
    check(!timed.planning.overlap_ns && !timed.planning.overlapping);
    ps5::gpu::SubmissionCapture capture{};
    capture.sequence = 1;
    capture.commands = commands;
    trace.emit(capture, DrawTimeline::now(), 2, baseline);
    check(!trace.match(commands, 3, baseline).complete);
    for (auto index : {1, 4, 5, 6}) {
        commands.words[index] ^= 1;
        check(!match().complete);
        commands.words[index] ^= 1;
    }
    commands.words.pop_back();
    check(!match().complete);
    commands.words.push_back(2);
    // A valid zero-count draw still occupies a packet and a position.
    commands.words[8] = 0;
    trace.activate(*baseline);
    record(16, 6);
    record(28, 0);
    trace.submit();
    check(match().complete && match().total == 2);
    ++commands.address;
    check(!match().complete);
    --commands.address;
    commands.words[8] = 9;
    trace.reset();
    check(!match().complete && !match().matched);
    trace.activate(*baseline);
    record(28, 9);
    trace.submit();
    check(!match().complete && match().matched == 1);
    trace.activate(*baseline);
    record(28, 9);
    record(16, 6);
    trace.submit();
    check(!match().complete);
    check(std::string_view(match().failure) == "invalid_token_or_order");
    trace.activate(*baseline);
    trace.commit({1, 3, base, top, base + 28, base + 16, base + 28, 6}, DrawTimeline::now());
    record(16, 6);
    record(28, 9);
    trace.submit();
    check(!match().complete && match().matched == 2);
    baseline->cursor += 12;
    baseline->words.assign(commands.words.begin(), commands.words.begin() + 7);
    trace.activate(*baseline);
    record(28, 9);
    trace.submit();
    check(!match().complete && match().preexisting == 1 && match().matched == 1);

    baseline->cursor = base;
    baseline->words.clear();
    commands.words.clear();
    trace.activate(*baseline);
    for (size_t i = 0; i <= DrawTimeline::limit; ++i) {
        record(i * 12, 6);
        commands.words.insert(commands.words.end(), {draw, 6, 2});
    }
    trace.submit();
    check(!match().complete && match().matched == DrawTimeline::limit);
    check(std::string_view(match().failure) == "capacity");
    capture.sequence = 2;
    capture.commands = commands;
    trace.emit(capture, DrawTimeline::now(), 2, baseline);
}
