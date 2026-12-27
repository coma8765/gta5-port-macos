#include "../../experiments/gpu/indexed_library_cache.hpp"

#include <array>
#include <barrier>
#include <memory>
#include <stdexcept>
#include <thread>

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("indexed_library_cache_test");
}
}

int main() {
    using Handle = std::shared_ptr<int>;
    using Cache = ps5::gpu::IndexedLibraryCache<Handle, Handle, unsigned, 2, 6>;
    const auto device = std::make_shared<int>(1);
    const auto other = std::make_shared<int>(1);
    const std::array<uint8_t,3> a{1,0,2}, b{1,0,3};
    unsigned calls = 0;
    auto compile = [&] { return std::make_shared<int>(++calls); };
    std::weak_ptr<int> retained;
    {
        Cache cache;
        auto source = a;
        auto first = cache.get(device,1,source,compile);
        source.back() = 3;
        auto second = cache.get(device,1,source,compile);
        check(first != second && cache.get(device,1,a,compile) == first && calls == 2);
        // Touching the first made the second the least recently used.
        retained = second;
        second.reset();
        auto variant = cache.get(device,2,a,compile);
        check(variant != first && retained.expired());
        check(cache.get(other,2,a,compile) != variant);
        check(calls == 4);
        retained = variant;
    }
    check(retained.expired());

    {
        Cache cache;
        check(!cache.get(device,1,a,[] { return Handle{}; }));
        retained = cache.get(device,1,a,compile);
        check(!retained.expired());
        // The byte budget binds even before the entry count does.
        std::array<uint8_t,4> larger{};
        auto current = cache.get(device,1,larger,compile);
        check(retained.expired());
        std::array<uint8_t,7> oversized{};
        retained = cache.get(device,1,oversized,compile);
        check(retained.expired() && cache.get(device,1,larger,compile) == current);
        // Two tiny entries leave space in bytes, but no object slots.
        const auto one = std::span(a).first(1);
        retained = cache.get(device,1,one,compile);
        cache.get(device,2,one,compile);
        check(!retained.expired());
        cache.get(device,3,one,compile);
        check(retained.expired());
    }

    // Concurrent misses may compile independently, but must both receive
    // the same published library. The compiler runs outside the cache lock.
    Cache cache;
    std::barrier gate(2);
    auto load = [&] {
        return cache.get(device,1,b,[&] {
            gate.arrive_and_wait();
            return std::make_shared<int>(3);
        });
    };
    Handle result;
    std::thread thread([&] { result = load(); });
    auto from_main = load();
    thread.join();
    check(result && result == from_main && result == cache.get(device,1,b,compile));
}
