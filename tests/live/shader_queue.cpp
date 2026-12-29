#include "../../experiments/live/shader_queue.hpp"

#include <atomic>
#include <chrono>
#include <iostream>
#include <source_location>
#include <string_view>

using namespace ps5::runtime::live_profile;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Queue = ShaderQueue<int>;

void check(bool condition, std::source_location site = std::source_location::current()) {
    if (!condition) throw std::logic_error("shader_queue assertion at line " + std::to_string(site.line()));
}

template<class Error = std::runtime_error>
void expect(std::string_view message, auto operation) {
    try { operation(); }
    catch (const Error& e) {
        if (e.what() == message) return;
        throw;
    }
    throw std::logic_error("expected " + std::string(message));
}

// Synchronize on actual entry into the fake compiler. Deadlines only guard against hangs.
struct Gate {
    std::promise<void> entered, release;
    void pause() {
        entered.set_value();
        check(release.get_future().wait_for(5s) == std::future_status::ready);
    }
    void started() { check(entered.get_future().wait_for(5s) == std::future_status::ready); }
    void open() { release.set_value(); }
};

auto value(int result) {
    return [result](auto, auto) { return std::vector{result}; };
}

void coalescing_and_capacity() {
    Gate gate;
    Queue queue(4);
    auto first = queue.prepare_async({{"a", "b", "a"}, [&](auto indices, auto) {
        check(indices.size() == 2 && indices[0] == 0 && indices[1] == 1);
        gate.pause();
        return std::vector{11, 22};
    }});
    gate.started();
    auto live = queue.lookup("b");
    check(live.valid() && live.wait_for(0s) == std::future_status::timeout);
    auto second = queue.prepare_async({{"b", "c"}, [](auto indices, auto) {
        check(indices.size() == 1 && indices[0] == 1);
        return std::vector{33};
    }});
    // One free slot. Reject the entire request including its duplicate and first new key.
    expect("shader_queue_full", [&] { queue.prepare_async({{"a", "d", "e"}, {}}); });
    check(!queue.lookup("d").valid() && !queue.lookup("e").valid());
    auto other = queue.prepare_async({{"b"}, value(44), 1});
    auto proof = queue.lookup(queue.session(), "b", 1);
    gate.open();
    check(first[0].get() == 11 && first[1].get() == 22 && first[2].get() == 11);
    check(second[0].get() == 22 && second[1].get() == 33 && live.get() == 22);
    check(other[0].get() == 44 && proof.get() == 44);
    auto stats = queue.statistics();
    check(stats.submitted == 4 && stats.joined == 2 && stats.peak == 4 && stats.completed == 4);
}

void failure_and_retry() {
    Queue queue;
    auto fail = [](auto, auto) -> std::vector<int> { throw std::runtime_error("compile_error"); };
    auto failed = queue.prepare_async({{"a", "a", "b"}, fail});
    for (auto& future : failed)
        expect("compile_error", [&] { (void)queue.wait_until(future, Clock::now() + 5s); });
    auto incomplete = queue.prepare_async({{"a", "a"}, [](auto, auto) { return std::vector<int>{}; }});
    for (auto& future : incomplete)
        expect("shader_batch_size", [&] { (void)future.get(); });
    check(queue.statistics().failed == 3);
    check(queue.prepare_async({{"a"}, value(44)})[0].get() == 44);
}

void settle_pending(bool timeout) {
    Gate gate;
    std::atomic<bool> queued_started{};
    Queue queue;
    auto owner = queue.session();
    auto running = queue.prepare_async(owner, {{"a"}, [&](auto, auto) {
        gate.pause();
        return std::vector{11};
    }});
    gate.started();
    auto waiting = queue.prepare_async(owner, {{"a", "b"}, [&](auto, auto) {
        queued_started = true;
        return std::vector{22};
    }});
    if (timeout)
        expect("shader_queue_timeout", [&] { (void)queue.wait_until(waiting[0], Clock::now()); });
    else
        check(queue.cancel(owner));
    check(owner.stop_requested());
    for (auto& future : {running[0], waiting[0], waiting[1]}) {
        check(future.wait_for(0s) == std::future_status::ready);
        expect(timeout ? "shader_queue_timeout" : "cancelled", [&] { (void)future.get(); });
    }
    gate.open();
    check(queue.prepare_async({{"a"}, value(33)})[0].get() == 33);
    check(!queued_started);
}

void late_response(bool fail) {
    Gate old, current;
    std::atomic<int> cache{};
    int pixels = 0;
    Queue queue(3, 4, 2);
    auto a = queue.session();
    auto ready = queue.prepare_async(a, {{"ready"}, value(10)})[0];
    check(ready.get() == 10);
    auto stale = queue.prepare_async(a, {{"shader"}, [&, a](auto, auto) {
        old.pause();
        (void)queue.publish(a, [&] { cache = 11; });
        if (fail) throw std::runtime_error("late_compile_error");
        return std::vector{11};
    }, 42, 7})[0];
    old.started();
    check(queue.cancel(a));
    auto b = queue.session();
    auto fresh = queue.prepare_async(b, {{"shader"}, [&](auto, auto) {
        current.pause();
        return std::vector{22};
    }, 42, 7})[0];
    current.started();
    check(!queue.cancel(a) && !queue.lookup(a, "shader", 42).valid());
    expect("cancelled", [&] { queue.prepare_async(a, {{"shader"}, value(11), 42, 7}); });
    expect("cancelled", [&] { (void)queue.wait_until(ready, Clock::now() + 5s); });
    check(!queue.publish(a, [&] { pixels = ready.get(); }));

    // B holds one of two workers. This fence can only finish after A's completion path.
    auto fence = queue.prepare_async(b, {{"fence"}, value(1)})[0];
    auto before = queue.statistics();
    old.open();
    check(queue.wait_until(fence, Clock::now() + 5s) == 1);
    auto after = queue.statistics();
    check(after.completed == before.completed + 1 && after.failed == before.failed);
    expect("cancelled", [&] { (void)stale.get(); });
    check(cache == 0 && pixels == 0 && fresh.wait_for(0s) == std::future_status::timeout);
    auto joined = queue.lookup(b, "shader", 42);
    check(joined.valid());
    current.open();
    int result = queue.wait_until(fresh, Clock::now() + 5s);
    check(queue.publish(b, [&] { cache = pixels = result; }));
    check(joined.get() == 22 && cache == 22 && pixels == 22);
}

void close_during_publication() {
    Gate commit;
    std::promise<void> closing;
    std::atomic<bool> committed{};
    Queue queue;
    auto owner = queue.session();
    auto writer = std::async(std::launch::async, [&] {
        return queue.publish(owner, [&] { commit.pause(); committed = true; });
    });
    commit.started();
    auto closer = std::async(std::launch::async, [&] {
        closing.set_value();
        return queue.cancel(owner) && committed.load();
    });
    check(closing.get_future().wait_for(5s) == std::future_status::ready);
    check(closer.wait_for(0s) == std::future_status::timeout);
    commit.open();
    check(writer.get() && closer.get());
}

void scheduling() {
    expect<std::invalid_argument>("invalid_shader_queue_budget", [] { Queue invalid(5, 1, 2); });
    Gate slow, busy;
    std::atomic<int> order{};
    Queue queue(5, 5, 2); // Two requests can each fan out to two stages.
    auto unrelated = queue.prepare_async({{"slow"}, [&](auto, auto) {
        slow.pause();
        return std::vector{11};
    }})[0];
    slow.started();
    auto blocked = queue.prepare_async({{"busy"}, [&](auto, auto) {
        busy.pause();
        return std::vector{++order};
    }})[0];
    busy.started();
    auto compile = [&](auto, auto) { return std::vector{++order}; };
    auto later = queue.prepare_async({{"later"}, compile, 1, 5})[0];
    auto first = queue.prepare_async({{"first"}, compile, 1, 9})[0];
    auto promoted = queue.prepare_async({{"first"}, {}, 1, 1})[0];
    expect("shader_queue_full", [&] { queue.prepare_async({{"later", "x", "y"}, {}, 1, 0}); });
    busy.open();
    check(blocked.get() == 1 && first.get() == 2 && promoted.get() == 2 && later.get() == 3);
    check(unrelated.wait_for(0s) == std::future_status::timeout);
    slow.open();
    check(unrelated.get() == 11);
}

void shutdown_while_running() {
    Gate gate;
    Queue queue(2);
    auto active = queue.prepare_async({{"a"}, [&](auto, auto) {
        gate.pause();
        return std::vector{11};
    }})[0];
    gate.started();
    auto waiting = queue.prepare_async({{"a", "b"}, value(22)});
    std::promise<size_t> stopped;
    std::stop_callback on_stop(queue.session(), [&] { stopped.set_value(queue.statistics().failed); });
    auto closing = std::async(std::launch::async, [&] { queue.shutdown(); });
    check(stopped.get_future().get() == 2);
    check(closing.wait_for(0s) == std::future_status::timeout);
    for (auto& future : {active, waiting[0], waiting[1]}) {
        check(future.wait_for(0s) == std::future_status::ready);
        expect("cancelled", [&] { (void)future.get(); });
    }
    expect("shader_queue_closed", [&] { queue.prepare_async({{"a"}, value(33)}); });
    gate.open();
    closing.get();
    queue.shutdown();
    check(queue.statistics().completed == 0);
}

void destructor_stops_compiler() {
    std::promise<void> started, stopped;
    Queue::ShaderFuture cancelled;
    {
        Queue closing;
        cancelled = closing.prepare_async({{"stop"}, [&](auto, std::stop_token stop) {
            std::stop_callback on_stop(stop, [&] { stopped.set_value(); });
            started.set_value();
            check(stopped.get_future().wait_for(5s) == std::future_status::ready);
            return std::vector{11};
        }})[0];
        check(started.get_future().wait_for(5s) == std::future_status::ready);
    }
    expect("cancelled", [&] { (void)cancelled.get(); });
}

int main() try {
    coalescing_and_capacity();
    failure_and_retry();
    settle_pending(false);
    settle_pending(true);
    late_response(false);
    late_response(true);
    close_during_publication();
    scheduling();
    shutdown_while_running();
    destructor_stops_compiler();
    return 0;
} catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
