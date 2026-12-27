#include "queue_completion.hpp"

#include <stdexcept>
#include <string_view>
#include <vector>

using ps5::runtime::live_profile::QueueCompletion;

static void check(bool ok) {
    if (!ok) throw std::logic_error("queue completion invariant");
}

static void reject(std::string_view reason, auto attempt) {
    try { attempt(); }
    catch (const std::runtime_error& e) {
        check(reason == e.what());
        return;
    }
    throw std::logic_error("unexpected completion");
}

int main() {
    QueueCompletion queue{2}, other{3};
    unsigned writes{};
    std::vector<uint32_t> flips;
    auto write = [&] { ++writes; };
    auto display = [&](uint32_t index) {
        check(writes == flips.size() + 2); // One earlier offscreen write.
        flips.push_back(index);
    };

    const auto offscreen = queue.reserve();
    queue.publish(offscreen, write, display);
    check(writes == 1 && flips.empty() && !offscreen.slot_ticket);
    reject("stale_queue_completion", [&] { queue.publish(offscreen, write); });
    reject("invalid_live_rendering_wait", [&] { (void)queue.reserve(0, 2); });
    reject("invalid_live_flip_slot", [&] { (void)queue.reserve(2); });

    // An abandoned renderer and a failed write leave slot zero unretired.
    { auto abandoned = queue.reserve(0); check(abandoned.slot_ticket == 1); }
    const auto failed = queue.reserve(0, 0);
    reject("write_failed", [&] {
        queue.publish(failed, [] { throw std::runtime_error("write_failed"); }, display);
    });
    const auto first = queue.reserve(0, 0);
    check(first.slot_ticket == 1 && first.wait_ticket == 1);
    reject("stale_queue_completion", [&] { queue.publish(failed, write); });
    const auto third = other.reserve(2);
    other.publish(third, [] {}, [](uint32_t slot) { check(slot == 2); });
    const auto foreign = other.reserve(0);
    reject("stale_queue_completion", [&] { queue.publish(foreign, write); });
    reject("live_flip_slot_still_reserved", [&] { (void)queue.reserve(0); });
    reject("live_rendering_wait_pending", [&] { (void)queue.reserve(1, 0); });
    reject("queue_completion_pending", [&] { (void)queue.reserve(1); });
    check(writes == 1 && flips.empty());
    queue.publish(first, [&] {
        reject("stale_queue_completion", [&] { queue.publish(first, write); });
        write();
    }, display);
    const auto second = queue.reserve(1, 0);
    check(second.slot_ticket == 1 && second.wait_ticket == 1);
    queue.publish(second, write, display);
    const auto repeat = queue.reserve(0, 1);
    check(repeat.slot_ticket == 2 && repeat.wait_ticket == 1);
    queue.publish(repeat, write, display);
    const auto readback = queue.reserve(0, 0);
    check(readback.slot_ticket == 3 && readback.wait_ticket == 3);
    queue.publish(readback, write);
    check(writes == 5 && flips == std::vector<uint32_t>{0, 1, 0});
}
