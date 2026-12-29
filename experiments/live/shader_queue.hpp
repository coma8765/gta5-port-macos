#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace ps5::runtime::live_profile {

using ShaderKey = std::string;
struct ShaderCacheStats {
    size_t submitted{}, joined{}, completed{}, failed{}, peak{};
};

// The GPU cache holds completed artifacts. This queue owns one session's
// pending work and passes the first index for each new key to the compiler.
template<class ShaderResult>
class ShaderQueue {
    // A validated batch must reach every promise without a partial move failure.
    static_assert(std::is_nothrow_move_constructible_v<ShaderResult>);
public:
    using Session = std::stop_token;
    using Prepare = std::function<std::vector<ShaderResult>(std::span<const size_t>, Session)>;
    struct ShaderRequest {
        std::vector<ShaderKey> keys;
        Prepare prepare;
        uint64_t submission{}; // Scope packet proofs; immutable work may use zero.
        size_t first_draw{SIZE_MAX};
    };

    class ShaderFuture {
        friend class ShaderQueue;
        Session owner;
        std::shared_future<ShaderResult> result;
        ShaderFuture(Session owner, std::shared_future<ShaderResult> result)
            : owner(std::move(owner)), result(std::move(result)) {}
    public:
        ShaderFuture() = default;
        bool valid() const { return result.valid(); }
        void wait() const { result.wait(); }
        auto wait_for(auto duration) const { return result.wait_for(duration); }
        const ShaderResult& get() const { return result.get(); }
    };

private:
    using Key = std::pair<uint64_t, ShaderKey>;
    struct Batch;
    struct Pending {
        Batch* batch; // Stable until removed from pending, including during compilation.
        std::promise<ShaderResult> promise;
        ShaderFuture future;
        Pending(Batch* batch, Session owner)
            : batch(batch), future(std::move(owner), promise.get_future().share()) {}
    };
    struct Batch {
        Prepare prepare;
        size_t first_draw;
        std::vector<size_t> indices;
        std::vector<std::pair<Key, std::shared_ptr<Pending>>> entries;
    };
    const size_t capacity, worker_limit;
    mutable std::mutex mutex;
    std::condition_variable changed;
    std::stop_source current;
    std::map<Key, std::shared_ptr<Pending>> pending;
    std::deque<std::unique_ptr<Batch>> batches;
    ShaderCacheStats stats;
    std::vector<std::jthread> workers;
    std::once_flag shutdown_once;

    bool active(const Session& owner) const {
        return current.stop_possible() && owner == current.get_token();
    }

    // Revoke ownership and settle even in-flight jobs before calling any
    // stop callbacks or destroying compiler captures outside the queue lock.
    void close(std::unique_lock<std::mutex> lock, std::stop_source next, const char* reason) {
        auto failure = std::make_exception_ptr(std::runtime_error(reason));
        auto prior = std::exchange(current, std::move(next));
        for (auto& [key, entry] : pending) entry->promise.set_exception(failure);
        stats.failed += pending.size();
        pending.clear();
        auto discarded = std::exchange(batches, {});
        lock.unlock();
        changed.notify_all();
        prior.request_stop();
    }

    void run() {
        for (;;) {
            std::unique_ptr<Batch> job;
            Session owner;
            {
                std::unique_lock lock(mutex);
                changed.wait(lock, [&] { return !current.stop_possible() || !batches.empty(); });
                if (!current.stop_possible()) return;
                auto next = std::min_element(batches.begin(), batches.end(), [](auto& a, auto& b) {
                    return a->first_draw < b->first_draw;
                });
                job = std::move(*next);
                batches.erase(next);
                owner = current.get_token();
            }

            std::vector<ShaderResult> results;
            std::exception_ptr failure;
            try {
                if (owner.stop_requested()) continue;
                results = job->prepare(job->indices, owner);
                if (results.size() != job->entries.size()) throw std::runtime_error("shader_batch_size");
            } catch (...) { failure = std::current_exception(); }

            std::lock_guard lock(mutex);
            if (!active(owner)) continue; // A new session may already use every key again.
            size_t index = 0;
            for (auto& [key, entry] : job->entries) {
                pending.erase(key);
                if (failure) {
                    ++stats.failed;
                    entry->promise.set_exception(failure);
                } else {
                    ++stats.completed;
                    entry->promise.set_value(std::move(results[index++]));
                }
            }
        }
    }

public:
    // The existing exporter is serial and uses up to eight stage jobs.
    // Opt in to concurrent requests only with independent compiler state.
    explicit ShaderQueue(size_t limit = 4096, size_t total_jobs = 8, size_t stage_jobs = 8)
        : capacity(limit), worker_limit(stage_jobs ? std::min(limit, total_jobs / stage_jobs) : 0) {
        if (!worker_limit) throw std::invalid_argument("invalid_shader_queue_budget");
    }
    ~ShaderQueue() { shutdown(); }

    Session session() const {
        std::lock_guard lock(mutex);
        return current.get_token();
    }
    bool cancel(const Session& owner) {
        std::unique_lock lock(mutex);
        if (!active(owner)) return false;
        close(std::move(lock), std::stop_source{}, "cancelled");
        return true;
    }
    // Only the external owner may join workers, never a compiler or stop callback.
    void shutdown() {
        std::call_once(shutdown_once, [&] {
            close(std::unique_lock(mutex), std::stop_source(std::nostopstate), "cancelled");
            workers.clear(); // Join before the renderer releases borrowed captures.
        });
    }

    // Perform validation and slow preparation first. Keep commit short and
    // synchronous; it runs under the same lock as close and must not reenter.
    bool publish(const Session& owner, auto&& commit) {
        std::lock_guard lock(mutex);
        if (!active(owner)) return false;
        std::forward<decltype(commit)>(commit)();
        return true;
    }

    // A missed deadline closes the entire session. Recheck ready values
    // here and use the original session again at the point of publication.
    const ShaderResult& wait_until(const ShaderFuture& future, std::chrono::steady_clock::time_point deadline) {
        {
            std::lock_guard lock(mutex);
            if (!active(future.owner)) throw std::runtime_error("cancelled");
        }
        if (future.result.wait_until(deadline) == std::future_status::timeout) {
            std::unique_lock lock(mutex);
            if (active(future.owner) && future.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                close(std::move(lock), std::stop_source{}, "shader_queue_timeout");
        }
        const auto& value = future.get();
        std::lock_guard lock(mutex);
        if (!active(future.owner)) throw std::runtime_error("cancelled");
        return value;
    }

    ShaderCacheStats statistics() const {
        std::lock_guard lock(mutex);
        return stats;
    }
    ShaderFuture lookup(const Session& owner, const ShaderKey& key, uint64_t submission = 0) const {
        std::lock_guard lock(mutex);
        if (!active(owner)) return {};
        auto it = pending.find({submission, key});
        return it == pending.end() ? ShaderFuture{} : it->second->future;
    }
    ShaderFuture lookup(const ShaderKey& key) const { return lookup(session(), key); }

    std::vector<ShaderFuture> prepare_async(ShaderRequest request) {
        return prepare_async(session(), std::move(request));
    }
    std::vector<ShaderFuture> prepare_async(const Session& owner, ShaderRequest request) {
        std::vector<ShaderFuture> futures;
        std::vector<Batch*> promote;
        auto batch = std::make_unique<Batch>();
        batch->prepare = std::move(request.prepare);
        batch->first_draw = request.first_draw;
        std::lock_guard lock(mutex);
        if (!current.stop_possible()) throw std::runtime_error("shader_queue_closed");
        if (!active(owner)) throw std::runtime_error("cancelled");
        decltype(pending) fresh;
        for (size_t i = 0; i < request.keys.size(); ++i) {
            Key key{request.submission, std::move(request.keys[i])};
            if (key.second.empty()) throw std::invalid_argument("empty_shader_key");
            if (auto prior = pending.find(key); prior != pending.end()) {
                promote.push_back(prior->second->batch);
                futures.push_back(prior->second->future);
                continue;
            }
            auto [it, inserted] = fresh.try_emplace(key);
            if (inserted) {
                if (pending.size() + fresh.size() > capacity) throw std::runtime_error("shader_queue_full");
                it->second = std::make_shared<Pending>(batch.get(), owner);
                batch->entries.emplace_back(std::move(key), it->second);
                batch->indices.push_back(i);
            }
            futures.push_back(it->second->future);
        }
        const auto count = fresh.size();
        if (count) {
            if (workers.size() < worker_limit) workers.emplace_back([this] { run(); });
            batches.push_back(std::move(batch));
            pending.merge(fresh);
            stats.peak = std::max(stats.peak, pending.size());
            changed.notify_one();
        }
        for (auto* prior : promote) prior->first_draw = std::min(prior->first_draw, request.first_draw);
        stats.submitted += count;
        stats.joined += futures.size() - count;
        return futures;
    }
};
}
