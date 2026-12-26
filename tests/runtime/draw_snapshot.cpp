#include "runtime/draw_snapshot_stats.hpp"

#include <chrono>
#include <semaphore>
#include <stdexcept>
#include <thread>
#include <type_traits>

namespace {
using namespace ps5::runtime;

void check(bool ok) {
    if (!ok) throw std::runtime_error("invalid draw snapshot");
}

void capture(Result& result, uint8_t tag) {
    auto& record = result.draw_inputs.emplace();
    auto& resource = record.sampled_backings.emplace_back().resource;
    resource.bytes.assign(32769, tag);
    record.initial_attachments.emplace_back().bytes.assign(65537, tag);
    record.enriched.emplace().resources.push_back(resource);
    record.enriched->sequence = tag;
    record.enriched->commands.words = {tag, tag};
}

void verify(const Result& result, uint8_t tag) {
    check(result.draw_inputs && result.submission_for_file() && result.submission_for_file()->sequence == tag);
    const auto& sampled = result.draw_inputs->sampled_backings.at(0).resource;
    check(sampled.bytes == std::vector<uint8_t>(32769, tag));
    check(result.draw_inputs->initial_attachments.at(0).bytes == std::vector<uint8_t>(65537, tag));
    check(result.submission_for_file()->resources.at(0) == sampled);
}

void ownership() {
    Result current;
    static_assert(std::is_same_v<decltype(*current.draw_inputs), const DrawInputRecording&>);
    current.draw_inputs.freeze();
    check(!current.draw_inputs);
    current.submission.emplace().sequence = 9;
    current.draw_inputs.emplace().reason = "unavailable";
    current.draw_inputs.freeze();
    const auto fallback = current;
    check(fallback.submission_for_file()->sequence == 9);
    check(std::string_view(fallback.draw_inputs->reason) == "unavailable");

    capture(current, 1);
    const auto original = current;
    const auto* bytes = current.draw_inputs->sampled_backings.at(0).resource.bytes.data();
    check(original.draw_inputs->sampled_backings.at(0).resource.bytes.data() != bytes);
    DrawSnapshotStats stats;
    stats.observe(current, original);
    current.draw_inputs.freeze();
    current.draw_inputs.freeze();
    const auto deferred = std::make_shared<const Result>(current);
    check(&*current.draw_inputs == &*deferred->draw_inputs);
    check(deferred->draw_inputs->sampled_backings.at(0).resource.bytes.data() == bytes);
    check(&*current.submission_for_file() == &*deferred->submission_for_file());
    check(&*current.submission != &*deferred->submission);
    stats.observe(current, *deferred);
    check(stats.deferred == 2 && stats.shared == 1 && stats.bytes == 2*stats.shared_bytes);
    check(stats.shared_bytes == 2*32769 + 65537 + 8);

    std::jthread reader([deferred] {
        for (unsigned i = 0; i < 64; ++i) verify(*deferred, 1);
    });
    current.clear_submission();
    check(!current.draw_inputs && !current.submission_for_file());
    capture(current, 2);
    current.draw_inputs.freeze();
    auto another = current;
    capture(another, 3);
    verify(original, 1);
    verify(*deferred, 1);
    verify(current, 2);
    verify(another, 3);
    check(fallback.submission_for_file()->sequence == 9);
}

void cancellation(bool share) {
    Result owner;
    capture(owner, 4);
    if (share) owner.draw_inputs.freeze();
    auto moved = std::move(owner);
    auto snapshot = std::make_shared<const Result>(moved);
    std::weak_ptr<const Result> weak = snapshot;
    std::binary_semaphore release{0};
    std::jthread reader([held = std::move(snapshot), &release](std::stop_token stop) {
        release.acquire();
        check(stop.stop_requested());
        verify(*held, 4); // teardown still owns every staged byte
    });
    moved.clear_submission();
    capture(owner, 5);
    check(reader.request_stop() && !weak.expired());
    release.release();
    reader.join();
    check(weak.expired());
    verify(owner, 5);
}

// Synthetic only. Stage fresh, identical input outside the timer. Include
// freezing, Result cloning, owner release, a persistent reader checking all
// bytes, final release and acknowledgement. No renderer or fences simulated.
void benchmark() {
    using Clock = std::chrono::steady_clock;
    constexpr size_t image = 4u << 20;
    Result fixture;
    fixture.submission.emplace().commands.words.assign(8192, 91);
    auto& record = fixture.draw_inputs.emplace();
    record.sampled_backings.emplace_back().resource.bytes.assign(image, 65);
    record.initial_attachments.emplace_back().bytes.assign(image, 19);
    record.enriched.emplace().resources.resize(128);
    for (auto& r : record.enriched->resources) r.bytes.assign(2048, 89);

    std::binary_semaphore ready{0}, done{0};
    std::shared_ptr<const Result> pending;
    std::jthread worker([&] {
        for (;;) {
            ready.acquire();
            if (!pending) return;
            const auto& data = *pending->draw_inputs;
            check(pending->submission == fixture.submission && data.enriched == record.enriched);
            check(data.sampled_backings.at(0).resource == record.sampled_backings.at(0).resource);
            check(data.initial_attachments.at(0).bytes == record.initial_attachments.at(0).bytes);
            pending.reset();
            done.release();
        }
    });
    std::puts("round,position,shared,bytes,clone_ns,roundtrip_ns");
    for (int round = -2; round < 24; ++round) {
        for (int i = 0; i < 4; ++i) {
            const bool share = (i == 1 || i == 2) != (round % 2 != 0);
            auto input = fixture;
            const auto start = Clock::now();
            if (share) input.draw_inputs.freeze();
            pending = std::make_shared<const Result>(input);
            const auto cloned = Clock::now();
            DrawSnapshotStats stats;
            stats.observe(input, *pending);
            check(stats.shared == share && stats.bytes == 2*image + 128*2048);
            ready.release();
            input.clear_submission();
            done.acquire();
            const auto end = Clock::now();
            if (round >= 0)
                std::printf("%d,%d,%d,%" PRIu64 ",%lld,%lld\n", round, i, int(share), stats.bytes,
                            static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(cloned-start).count()),
                            static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(end-start).count()));
        }
    }
    ready.release();
}
}

int main(int argc, char** argv) {
    ownership();
    cancellation(false);
    cancellation(true);
    if (argc == 1) return 0;
    if (argc != 2 || std::string_view(argv[1]) != "--bench") return 2;
    benchmark();
}
