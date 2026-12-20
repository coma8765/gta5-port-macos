#pragma once
#include "rosetta_wire.hpp"
#include <span>

namespace ps5::cpu::rosetta {
enum class Backend { arm64, rosetta };
class Worker {
    const Backend backend;
    int fd{-1};
    pid_t pid{-1};
    Header request{version, 0, 0, 0};
    struct Key {
        uint32_t first{}, count{};
        bool update{};
        uint64_t used{};
    };
    struct Reply { Bytes source, previous, values, changes; };
    // Metadata is contiguous so unsuccessful lookups don't touch payloads.
    static constexpr unsigned slots = 32;
    std::array<Key, slots> keys{};
    std::array<Reply, slots> replies;
    unsigned active{};
    uint64_t accesses{}, hits{};
    uint64_t batches{}, iterations{}, instructions{}, failures{};
    void close_worker();
public:
    Bytes input, output;
    explicit Worker(Backend selected);
    bool native() const { return backend == Backend::arm64; }
    Worker(const Worker&) = delete;
    ~Worker();
    bool cached(bool update, uint32_t index, std::span<const uint8_t> input,
                std::span<const uint8_t> old);
    bool compute(bool update, uint32_t index, std::span<const uint8_t> input,
                 std::span<const uint8_t> old);
    std::span<const uint8_t> values(uint32_t index, size_t count) const {
        return std::span(replies[active].values).subspan(index - keys[active].first, count);
    }
    bool changed(uint32_t index) const {
        return replies[active].changes[index - keys[active].first];
    }
    void record(unsigned n, unsigned charge) {
        ++batches;
        iterations += n;
        instructions += charge;
    }
};
}
