#pragma once

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace ps5::runtime::live_profile {

using ShaderKey = std::string;
struct ShaderCacheStats {
    size_t submitted{}, joined{}, completed{}, failed{}, peak{};
};

// A single compiler owner. The GPU cache holds completed artifacts, this
// queue holds only pending work. The producer receives the first index for
// each new key, so it can project one pack instead of launching per draw.
template<class ShaderResult>
class ShaderQueue {
public:
    using ShaderFuture = std::shared_future<ShaderResult>;
    using Prepare = std::function<std::vector<ShaderResult>(std::span<const size_t>, std::stop_token)>;
    struct ShaderRequest {
        std::vector<ShaderKey> keys;
        Prepare prepare;
    };
private:
    struct Pending {
        std::promise<ShaderResult> promise;
        ShaderFuture future = promise.get_future().share();
    };
    struct Batch {
        Prepare prepare;
        std::vector<size_t> indices;
        std::vector<std::pair<ShaderKey, std::shared_ptr<Pending>>> entries;
    };
    const size_t capacity;
    mutable std::mutex mutex;
    std::condition_variable_any changed;
    std::map<ShaderKey, std::shared_ptr<Pending>> pending;
    std::deque<Batch> batches;
    ShaderCacheStats stats;
    std::jthread worker;

    void run(std::stop_token stop) {
        std::unique_lock lock(mutex);
        for (;;) {
            changed.wait(lock, stop, [&] { return !batches.empty(); });
            if (batches.empty()) return;
            auto job = std::move(batches.front());
            batches.pop_front();
            lock.unlock();
            std::vector<ShaderResult> results;
            std::exception_ptr failure;
            try {
                if (stop.stop_requested()) throw std::runtime_error("cancelled");
                results = job.prepare(job.indices, stop);
                if (results.size() != job.entries.size()) throw std::runtime_error("shader_batch_size");
            } catch (...) { failure = std::current_exception(); }
            lock.lock();
            size_t index = 0;
            for (auto& [key, entry] : job.entries) {
                pending.erase(key);
                if (failure) {
                    ++stats.failed;
                    entry->promise.set_exception(failure);
                } else {
                    ++stats.completed;
                    entry->promise.set_value(std::move(results[index++]));
                }
            }
            lock.unlock();
            job = {};
            results.clear();
            lock.lock();
        }
    }
public:
    explicit ShaderQueue(size_t limit = 4096) : capacity(limit) {}
    // The producer has stopped. Settle all outstanding futures before
    // reporting final counters, including cancellation during replay.
    void shutdown() {
        if (worker.joinable()) {
            worker.request_stop();
            worker.join();
        }
    }
    ShaderCacheStats statistics() const {
        std::lock_guard lock(mutex);
        return stats;
    }
    ShaderFuture lookup(const ShaderKey& key) const {
        std::lock_guard lock(mutex);
        auto it = pending.find(key);
        return it == pending.end() ? ShaderFuture{} : it->second->future;
    }
    std::vector<ShaderFuture> prepare_async(ShaderRequest request) {
        std::vector<ShaderFuture> futures;
        std::unique_lock lock(mutex);
        Batch batch{std::move(request.prepare), {}, {}};
        std::map<ShaderKey, std::shared_ptr<Pending>> fresh;
        for (size_t i = 0; i < request.keys.size(); ++i) {
            auto& key = request.keys[i];
            if (key.empty()) throw std::invalid_argument("empty_shader_key");
            if (auto prior = pending.find(key); prior != pending.end()) {
                futures.push_back(prior->second->future);
                continue;
            }
            auto [it, inserted] = fresh.try_emplace(key);
            if (inserted) {
                if (pending.size() + fresh.size() > capacity) throw std::runtime_error("shader_queue_full");
                it->second = std::make_shared<Pending>();
                batch.entries.emplace_back(key, it->second);
                batch.indices.push_back(i);
            }
            futures.push_back(it->second->future);
        }
        const auto count = fresh.size();
        if (count) {
            if (!worker.joinable()) worker = std::jthread([this](std::stop_token stop) { run(stop); });
            batches.push_back(std::move(batch));
            pending.merge(fresh);
            stats.peak = std::max(stats.peak, pending.size());
            changed.notify_one();
        }
        stats.submitted += count;
        stats.joined += futures.size() - count;
        return futures;
    }
};
}
