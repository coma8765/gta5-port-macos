#pragma once

#include "ps5/cpu.hpp"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <numeric>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ps5::services {
// The live bridge owns executable-address, stack and callback-return checks.
// Merge indices so each comparison receives two original guest addresses.
// Each reply consumes one index, even for an inconsistent comparator.
class ScopedSort {
    uint64_t base{};
    size_t width{}, run{}, left{}, middle{}, right{}, end{}, out{};
    std::vector<uint8_t> original;
    std::vector<uint16_t> order, merged;
    bool pending{};

    void start_pair() {
        left = out;
        middle = right = std::min(out + run, order.size());
        end = std::min(out + 2 * run, order.size());
    }

    void commit(cpu::GuestMemory& memory) const {
        // A guest callback or a different scheduled thread may have changed
        // the records. Never overwrite those changes with a stale permutation.
        std::vector<uint8_t> result(original.size());
        if (memory.read(base, result) != cpu::CopyResult::ok)
            throw std::runtime_error("sort_read_denied");
        if (result != original) throw std::runtime_error("sort_input_changed");
        for (size_t i = 0; i < order.size(); ++i)
            std::memcpy(result.data() + i * width, original.data() + order[i] * width, width);
        if (memory.write(base, result) != cpu::CopyResult::ok)
            throw std::runtime_error("sort_write_denied");
    }

public:
    enum class Limit { standard, live };

    // The dispatcher handles zero and one element without calling the guest.
    void begin(cpu::GuestMemory& memory, const cpu::Registers& r, Limit limit = Limit::standard) {
        if (pending) throw std::runtime_error("invalid_sort_state");
        // The live bridge opts in with large mappings. Only the final
        // checked permutation needs a second buffer of the same size.
        const size_t byte_limit = limit == Limit::live ? 8u << 20 : 1u << 20;
        // The larger profile can use every representable uint16_t index.
        // Two index arrays cost at most 256 KiB and 16 merge passes bound
        // callback work even when the comparator is inconsistent.
        const size_t max_count = limit == Limit::live ? size_t{UINT16_MAX} + 1 : 4096;
        if (!r.rdi || r.rsi < 2 || r.rsi > max_count || !r.rdx || r.rdx > byte_limit / r.rsi ||
            r.rdi > UINT64_MAX - (r.rsi * r.rdx - 1))
            throw std::runtime_error("invalid_sort_extent");
        const auto size = r.rsi * r.rdx;
        if (!r.rcx || (r.rcx >= r.rdi && r.rcx - r.rdi < size))
            throw std::runtime_error("unsupported_sort_comparator");
        base = r.rdi;
        width = r.rdx;
        original.resize(size);
        if (memory.read(base, original) != cpu::CopyResult::ok)
            throw std::runtime_error("sort_read_denied");
        order.resize(r.rsi);
        merged.resize(r.rsi);
        std::iota(order.begin(), order.end(), uint16_t{});
        run = 1;
        out = 0;
        start_pair();
        pending = true;
    }

    std::pair<uint64_t, uint64_t> operands() const {
        if (!pending) throw std::runtime_error("invalid_sort_state");
        return {base + order[left] * width, base + order[right] * width};
    }

    bool resume(cpu::GuestMemory& memory, int32_t comparison) {
        if (!pending) throw std::runtime_error("invalid_sort_state");
        merged[out++] = comparison <= 0 ? order[left++] : order[right++];
        while (left == middle || right == end) {
            // A trailing unpaired run is copied without another callback.
            while (left < middle) merged[out++] = order[left++];
            while (right < end) merged[out++] = order[right++];
            if (out == order.size()) {
                order.swap(merged);
                run *= 2;
                if (run >= order.size()) {
                    pending = false;
                    commit(memory);
                    return true;
                }
                out = 0;
            }
            start_pair();
        }
        return false;
    }

    // Call only after proving the guest compares unsigned leading dwords.
    // Use the callback merge order for ties and copy each payload intact.
    void finish_u32_key(cpu::GuestMemory& memory) {
        if (!pending || width < sizeof(uint32_t)) throw std::runtime_error("invalid_sort_state");
        const auto key = [&](size_t index) {
            uint32_t value;
            std::memcpy(&value, original.data() + order[index] * width, sizeof(value));
            return value;
        };
        do {
            const auto a = key(left), b = key(right);
            if (resume(memory, (a > b) - (a < b))) return;
        } while (true);
    }
};
} // namespace ps5::services
