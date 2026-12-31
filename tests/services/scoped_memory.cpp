#include "services/scoped_memory.hpp"

#include <set>

using namespace ps5;
using namespace ps5::services;

namespace {
void require(bool ok, const char* message) {
    if (!ok) throw std::logic_error(message);
}

void rejects(std::string_view reason, auto fn) {
    try {
        fn();
    } catch (const std::runtime_error& e) {
        if (e.what() == reason) return;
        throw;
    }
    throw std::logic_error("invalid operation accepted");
}

struct Memory final : cpu::GuestMemory {
    // Include a few bytes immediately below the arena as ordinary writable RAM.
    static constexpr auto start = Heap::base - 64;
    std::vector<uint8_t> bytes = std::vector<uint8_t>(64 + Heap::capacity, 0xa5);
    bool writable = true;
    size_t secondary_write{};

    cpu::CopyResult read(uint64_t addr, std::span<uint8_t> out) override {
        auto i = addr - start;
        if (i > bytes.size() || out.size() > bytes.size() - i) return cpu::CopyResult::unmapped;
        std::copy_n(bytes.data() + i, out.size(), out.data());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t addr, std::span<const uint8_t> in) override {
        if (!writable) return cpu::CopyResult::protected_access;
        // Check a full secondary calloc without keeping another arena-sized copy.
        if (addr == Heap::secondary_base && in.size() <= Heap::expanded_capacity) {
            require(std::ranges::all_of(in, [](auto byte) { return byte == 0; }), "nonzero secondary calloc");
            secondary_write = in.size();
            return cpu::CopyResult::ok;
        }
        auto i = addr - start;
        if (i > bytes.size() || in.size() > bytes.size() - i) return cpu::CopyResult::unmapped;
        std::copy(in.begin(), in.end(), bytes.data() + i);
        return cpu::CopyResult::ok;
    }
};
}

int main() {
    std::set<std::string_view> unique;
    for (auto nid : allocation_nids)
        require(nid.size() == 11 && unique.insert(nid).second, "duplicate or malformed export");

    Memory memory;
    {
        Heap arena;
        constexpr size_t size = 2u << 20;
        auto source = arena.malloc(size + 1), target = arena.malloc(size + 1);
        auto copy = [&](uint64_t dst, uint64_t n) {
            return scoped_memory(memcpy_nid, arena, memory, {.rdi = dst, .rsi = source, .rdx = n});
        };
        memory.bytes[source - Memory::start + size - 1] = 42;
        constexpr size_t record = 1152;
        memory.bytes[source - Memory::start + record - 1] = 23;
        require(copy(source, record) == source && memory.bytes[source - Memory::start + record - 1] == 23,
                "self-copy of a live heap range");
        rejects("invalid_scoped_memory_range", [&] { copy(source, size + 2); });
        require(copy(target, size) == target && memory.bytes[target - Memory::start + size - 1] == 42,
                "bulk heap copy");
        rejects("memcpy_overlap", [&] { copy(source + 1, size); });
        rejects("memcpy_limit", [&] { copy(target, size + 1); });
        rejects("invalid_scoped_memory_range", [&] { copy(target + 2, size); });
        memory.writable = false;
        rejects("memcpy_write_denied", [&] { copy(target, size); });
        memory.writable = true;
    }
    Heap heap;
    auto call = [&](std::string_view nid, uint64_t a, uint64_t b = 0, uint64_t c = 0) {
        const cpu::Registers args{.rdi = a, .rsi = b, .rdx = c};
        if (!std::ranges::count(allocation_nids, nid)) return scoped_memory(nid, heap, memory, args);
        Allocation change;
        auto value = change.prepare(nid, heap, memory, args);
        change.commit(heap);
        return value;
    };
    rejects("unsupported_scoped_memory", [&] { call("gQX+4GDQjpM#A#A", 4); });
    require(!call(malloc_nid, UINT64_MAX) && !call(calloc_nid, UINT64_MAX, 2) &&
            !call(calloc_nid, 1ull << 63, 2), "allocation overflow");
    for (auto empty : {call(malloc_nid, 0), call(calloc_nid, 0, UINT64_MAX), call(realloc_nid, 0, 0)}) {
        require(heap.owns(empty, 0), "zero allocation");
        call(free_nid, empty);
    }
    call(free_nid, 0);
    memory.writable = false;
    rejects("calloc_write_denied", [&] { call(calloc_nid, 3, 5); });
    require(!heap.owns(Heap::base) && memory.bytes[64] == 0xa5, "failed calloc committed");
    memory.writable = true;
    auto p = call("2X5agFjKxMc", 3, 5);
    require(p == Heap::base && heap.owns(p, 15) && memory.bytes[79] == 0xa5 &&
            std::all_of(memory.bytes.begin() + 64, memory.bytes.begin() + 79,
                        [](auto b) { return !b; }), "calloc extent");
    require(call(memset_nid, p, 0x142, 8) == p && memory.bytes[64] == 0x42, "byte fill");
    require(call(memmove_nid, p + 3, p, 10) == p + 3 && memory.bytes[74] == 0x42 &&
            memory.bytes[75] == 0, "overlapping move");
    require(call(memcpy_nid, Memory::start, p, 15) == Memory::start &&
            std::equal(memory.bytes.begin(), memory.bytes.begin() + 15, memory.bytes.begin() + 64),
            "copy to nonheap guest memory");
    rejects("memcpy_overlap", [&] { call(memcpy_nid, p + 1, p, 8); });
    rejects("invalid_scoped_memory_range", [&] { call(memset_nid, p + 14, 7, 2); });
    rejects("invalid_scoped_memory_range", [&] { call(memcpy_nid, p, p - 1, 2); });
    rejects("invalid_scoped_memory_range", [&] { call(memmove_nid, UINT64_MAX, p, 2); });
    rejects("invalid_scoped_memory_range", [&] { call(memset_nid, 0, 0, 1); });
    for (auto nid : {memset_nid, memcpy_nid, memmove_nid})
        require(call(nid, UINT64_MAX, 0, 0) == UINT64_MAX, "empty range");
    rejects("unsupported_realloc_zero", [&] { call(realloc_nid, p, 0); });
    require(!call(realloc_nid, p, Heap::capacity) && heap.owns(p, 15), "failed resize lost block");
    memory.writable = false;
    rejects("realloc_write_denied", [&] { call(realloc_nid, p, 32); });
    memory.writable = true;
    auto q = call(realloc_nid, p, 32);
    require(q == p + 16 && heap.owns(q, 32) && !heap.owns(p) &&
            std::equal(memory.bytes.begin(), memory.bytes.begin() + 15, memory.bytes.begin() + 80),
            "resize prefix or rollback");
    rejects("invalid_scoped_memory_range", [&] { call(memcpy_nid, q, p, 1); });
    rejects("invalid_heap_free", [&] { call(free_nid, q + 1); });
    call(free_nid, q);
    rejects("invalid_heap_free", [&] { call(free_nid, q); });
    for (auto [alloc, release] : {std::pair{operator_new_nid, operator_delete_nid},
                                 std::pair{"hdm0YfMa7TQ", "MLWl90SFWNE"}}) {
        auto ptr = call(alloc, Heap::capacity);
        require(ptr == Heap::base && !call(malloc_nid, 1), "shared arena");
        rejects("operator_new_exhausted", [&] { call(alloc, 1); });
        require(!call(release, ptr) && !heap.owns(ptr), "delete");
    }
    auto full = call(calloc_nid, 2, Heap::capacity / 2);
    require(full == Heap::base && memory.bytes.back() == 0, "full arena calloc");
    Heap other;
    rejects("invalid_heap_free", [&] { Allocation{}.prepare(free_nid, other, memory, {.rdi = full}); });
    call(free_nid, full);

    heap.enable_secondary_arena(Heap::expanded_capacity);
    constexpr auto count = Heap::expanded_capacity / 8;
    require(!call(calloc_nid, count + 1, 8) && !call(calloc_nid, (1ull << 61) + 1, 8) &&
            !memory.secondary_write, "expanded calloc limit or multiplication overflow");
    auto large = call(calloc_nid, count, 8);
    require(large == Heap::secondary_base && heap.owns(large, Heap::expanded_capacity) &&
            memory.secondary_write == Heap::expanded_capacity, "expanded calloc extent");
    call(free_nid, large);
}
