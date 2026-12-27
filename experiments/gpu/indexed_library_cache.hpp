#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <list>
#include <mutex>
#include <span>
#include <vector>

namespace ps5::gpu {
// Keep the device alive with its libraries so a recycled device address
// cannot hit. Bound both the number of Metal objects and retained MSL bytes
// across all devices. Never retain a guest binding or a specialized function.
template<class Device, class Library, class Options, size_t Entries = 64, size_t Bytes = 8u << 20>
class IndexedLibraryCache {
    static_assert(Entries && Bytes);
    struct Entry {
        Device device;
        Options options;
        std::vector<uint8_t> source;
        Library library;
    };
    std::mutex mutex;
    std::list<Entry> entries;
    size_t used{};

public:
    Library get(Device device, Options options, std::span<const uint8_t> source, auto&& compile) {
        if (source.size() > Bytes) return compile();
        auto find = [&]() -> Library {
            for (auto it = entries.begin(); it != entries.end(); ++it) {
                if (it->device == device && it->options == options &&
                    std::ranges::equal(it->source,source)) {
                    entries.splice(entries.begin(),entries,it);
                    return it->library;
                }
            }
            return {};
        };
        {
            std::lock_guard lock(mutex);
            if (auto hit = find()) return hit;
        }
        // Compiling can block. Let other importers use unrelated libraries,
        // then check for a concurrent publication of this identical source.
        auto library = compile();
        if (!library) return {};
        std::list<Entry> evicted;
        std::lock_guard lock(mutex);
        if (auto hit = find()) return hit;
        while (entries.size() >= Entries || used > Bytes-source.size()) {
            used -= entries.back().source.size();
            evicted.splice(evicted.end(),entries,std::prev(entries.end()));
        }
        entries.push_front({device,options,{source.begin(),source.end()},library});
        used += source.size();
        return library;
    }
};
}
