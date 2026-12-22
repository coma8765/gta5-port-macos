#include "../../experiments/live/shader_queue.hpp"

#include <atomic>
#include <chrono>
#include <iostream>

using namespace ps5::runtime::live_profile;
using namespace std::chrono_literals;
using Queue = ShaderQueue<int>;

void check(bool condition) {
    if (!condition) throw std::logic_error("shader_queue assertion failed");
}

int main() try {
    Queue queue(3);
    std::promise<void> started, release;
    auto latch = release.get_future().share();
    auto first = queue.prepare_async({{"a", "b", "a"}, [&](auto indices, auto) {
        check(indices.size() == 2 && indices[0] == 0 && indices[1] == 1);
        started.set_value();
        check(latch.wait_for(5s) == std::future_status::ready);
        return std::vector{11, 22};
    }});
    check(started.get_future().wait_for(5s) == std::future_status::ready);
    auto live = queue.lookup("b");
    check(live.valid() && live.wait_for(0s) == std::future_status::timeout);
    auto second = queue.prepare_async({{"b","c"}, [](auto indices, auto) {
        check(indices.size() == 1 && indices[0] == 1);
        return std::vector{33};
    }});
    bool rejected = false;
    try { queue.prepare_async({{"a","d"}, {}}); }
    catch (const std::runtime_error&) { rejected = true; }
    check(rejected && !queue.lookup("d").valid());
    release.set_value();
    check(first[0].get()==11 && first[1].get()==22 && first[2].get()==11);
    check(second[0].get()==22 && second[1].get()==33 && live.get()==22);
    auto stats = queue.statistics();
    check(stats.submitted==3 && stats.joined==2 && stats.peak==3 && stats.completed==3);
    auto failed = queue.prepare_async({{"a","a"}, [](auto,auto){ return std::vector<int>{}; }});
    for (auto& future : failed) {
        try { future.get(); return 1; }
        catch (const std::runtime_error& e) { check(std::string(e.what())=="shader_batch_size"); }
    }
    check(queue.statistics().failed == 1);
    check(queue.prepare_async({{"a"}, [](auto,auto){return std::vector{44};}})[0].get()==44);
    std::promise<void> running;
    Queue::ShaderFuture cancelled;
    {
        Queue closing;
        cancelled = closing.prepare_async({{"stop"}, [&](auto, std::stop_token stop) {
            running.set_value();
            while (!stop.stop_requested()) std::this_thread::sleep_for(1ms);
            throw std::runtime_error("cancelled");
            return std::vector<int>{};
        }})[0];
        running.get_future().wait();
    }
    try { cancelled.get(); return 1; }
    catch (const std::runtime_error& e) { check(std::string(e.what())=="cancelled"); }
    return 0;
} catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
