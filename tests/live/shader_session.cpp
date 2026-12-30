#include "../../experiments/live/queue_completion.hpp"
#include "../../experiments/live/shader_queue.hpp"
#include "gpu/queue.hpp"
#include "shader_queue_fixture.hpp"

#include <iostream>
#include <optional>

using namespace ps5;
using namespace ps5::runtime::live_profile;
using namespace shader_test;

namespace {
using Queue = ShaderQueue<gpu::Frame>;
constexpr gpu::Word sequence = 1;

// Each guest starts at the same fence, flip slot and texture address.
// The portable GPU path decodes the packet, snapshots the current texture
// and translates the generated shader pair without a Metal device.
struct Guest {
    gpu::Word operation;
    std::array<uint8_t, 16> texture;
    gpu::FrameQueue frames{};
    QueueCompletion completion{1};
    QueueCompletion::Ticket ticket = completion.reserve(0);

    std::string key() const { return std::to_string(operation); }

    gpu::Frame prepare() {
        const gpu::Word commands[]{0xc0057600, 0, 0xff3c2814, 1, 0x2000, 1, 1,
            0xc0012d00, 3, 2, 0xc0064900, sequence, 0, 0, 0, 0, 0, 0};
        const gpu::Snapshot resources[]{{0x100002000, texture}};
        const gpu::Word fragment[]{0x7e0002ff, 0x3f800000, operation};
        return frames.submit({commands, resources}, gpu::triangle_vertex, fragment);
    }

    void retire(const gpu::Frame& frame) {
        completion.publish(ticket, [&] { frames.complete(frame.draw.fence); },
            [&](uint32_t slot) {
                check(slot == 0);
                frames.flip(frame.draw.fence);
            });
    }
};

void restart(bool timeout) {
    Guest a{0x020f0100, {42}}, b{0x030f0100, {99}}, retry{a.operation, {73}};
    Gate response;
    std::promise<void> exited;
    auto joined = exited.get_future();
    std::optional<gpu::Frame> published;
    bool rejected{};
    Queue queue(1); // The serial exporter must release capacity even while A is unwinding.
    auto owner = queue.session();
    auto stale = queue.prepare_async(owner, {{a.key(), a.key()}, [&](auto, auto token) {
        exited.set_value_at_thread_exit();
        const auto frame = a.prepare();
        response.pause();
        rejected = !queue.publish(token, [&] {
            published = frame;
            a.retire(frame);
        });
        return std::vector{frame};
    }, sequence, 0});
    response.started();
    if (timeout)
        expect("shader_queue_timeout", [&] { queue.wait_until(stale.front(), Clock::now()); });
    else
        check(queue.cancel(owner));
    for (auto& waiter : stale) {
        check(waiter.wait_for(0s) == std::future_status::ready);
        expect(timeout ? "shader_queue_timeout" : "cancelled", [&] { waiter.get(); });
    }

    auto run = [&](Guest& guest, gpu::ColorOp expected, Gate* delayed = nullptr) {
        const auto current = queue.session();
        auto pending = queue.prepare_async(current, {{guest.key()}, [&](auto, auto) {
            return std::vector{guest.prepare()};
        }, sequence, 0}).front();
        if (delayed) delayed->open();
        // The same worker cannot return this frame until A's late completion ran.
        const auto& frame = queue.wait_until(pending, Clock::now() + 5s);
        check(rejected && !published && !a.frames.last_completed() && !a.frames.last_flipped());
        check(!queue.lookup(current, guest.key(), sequence).valid());
        check(queue.publish(current, [&] {
            published = frame;
            guest.retire(frame);
        }));
        check(published && published->shaders.color_op == expected && published->draw.texture == guest.texture);
        check(guest.frames.last_completed() == sequence && guest.frames.last_flipped() == sequence);
        check(queue.cancel(current));
        published.reset();
    };
    run(b, gpu::ColorOp::swap_rb, &response);
    run(retry, gpu::ColorOp::identity);
    const auto deadline = Clock::now() + 5s;
    queue.shutdown();
    check(Clock::now() < deadline && joined.wait_for(0s) == std::future_status::ready);
    const auto stats = queue.statistics();
    check(stats.submitted == 3 && stats.joined == 1 && stats.completed == 2 && stats.failed == 1);
    std::cout << (timeout ? "timeout" : "cancel") << " A-B-A rejected=1 flips=2 worker_exited=1\n";
}
}

int main() try {
    restart(false);
    restart(true);
} catch (const gpu::Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
