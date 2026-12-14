#include "services/heap.hpp"

#include <array>

using namespace ps5;
using namespace ps5::services;

namespace {
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void check_binding(std::string symbol, auto accept, auto other) {
    constexpr uint64_t trap = 0x4000;
    loader::Binding b;
    b.symbol = symbol;
    b.type = 7;
    b.value = trap;
    b.required = {"libc.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    b.decision = loader::BindingDecision::bound;
    require(accept(b, trap) && !other(b, trap), "wrong heap service");
    require(!accept(b, trap + 1), "wrong trap");
    for (auto overload : {"ryUxD-60bKM#D#E", "3yxLpdKD0RA#D#E"}) {
        auto different = b;
        different.symbol = different.required.identifier = different.selected->identity.identifier = overload;
        require(!accept(different, trap), "accepted nothrow or aligned new");
    }
    b.deferred = true;
    require(!accept(b, trap), "deferred binding");
    b.deferred = false;
    b.selected->identity.version = "257/2";
    require(!accept(b, trap), "wrong provider version");
    b.selected->identity = b.required;
    b.required.module = "other.prx";
    require(!accept(b, trap), "wrong module");
    b.required = b.selected->identity;
    b.required.kind = loader::SymbolKind::data;
    require(!accept(b, trap), "data binding");
}

void reject_free(Heap& heap, uint64_t address) {
    try {
        heap.free(address);
    } catch (const std::runtime_error& e) {
        if (std::string_view(e.what()) != "invalid_heap_free") throw;
        return;
    }
    throw std::runtime_error("unexpected free success");
}

void check_first_fit() {
    Heap heap;
    const auto first = heap.malloc(1);
    const auto second = heap.malloc(17);
    const auto third = heap.malloc(16);
    const auto fourth = heap.malloc(33);
    require(first == Heap::base && second == first + 16 && third == second + 32 &&
            fourth == third + 16, "alignment or extent");
    heap.free(0);
    for (auto bad : std::array<uint64_t, 5>{first - 1, first + 1, second + 16,
                                           Heap::base + Heap::capacity, UINT64_MAX})
        reject_free(heap, bad);

    heap.free(first);
    heap.free(third);
    reject_free(heap, third);
    require(heap.malloc(17) == fourth + 48, "allocated across live range");
    require(heap.malloc(1) == first && heap.malloc(16) == third, "wrong first fit");

    heap.free(first);
    heap.free(third);
    heap.free(second);
    require(heap.malloc(64) == first, "failed two-sided coalescing");
    reject_free(heap, second);
}

void check_operator_new() {
    Heap heap;
    auto reject = [&](uint64_t size) {
        try {
            heap.operator_new(size);
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) != "operator_new_exhausted") throw;
            return;
        }
        throw std::runtime_error("throwing new returned on exhaustion");
    };
    reject(UINT64_MAX);
    reject(Heap::capacity + 1);
    const auto block = heap.malloc(17);
    const auto object = heap.operator_new(16);
    const auto empty = heap.operator_new(0);
    require(block == Heap::base && object == block + 32 && empty == object + Heap::alignment,
            "operator new did not share the aligned session heap");
    const auto tail = heap.operator_new(Heap::capacity - 64);
    require(tail == empty + Heap::alignment && !heap.malloc(1), "operator new extent");
    reject(1);
    reject(0);
    Heap other;
    require(other.operator_new(16) == Heap::base, "shared operator new state");
    heap.free(object);
    require(heap.operator_new(16) == object, "operator new did not reuse released storage");
    reject(1);
}

void check_contains() {
    Heap heap;
    const Heap& view = heap;
    require(!view.contains(Heap::base, 1), "unused heap range");
    const auto first = heap.malloc(32);
    const auto adjacent = heap.operator_new(17);
    const auto empty = heap.malloc(0);
    require(view.owns(first, 32) && !view.owns(first + 7, 25) && view.owns(adjacent, 17) &&
            !view.owns(adjacent, 32) && view.owns(empty, 0), "wrong requested extent");
    require(view.contains(first, 32) && view.contains(first + 7, 25) &&
            view.contains(adjacent, 17) && view.contains(adjacent + 16, 1), "live span rejected");
    require(!view.contains(first, 0) && !view.contains(first - 1, 2) &&
            !view.contains(first + 31, 2) && !view.contains(first, 49), "crossed live boundary");
    require(!view.contains(adjacent, 18) && !view.contains(adjacent + 17, 1) &&
            !view.contains(empty, 1), "exposed allocation padding");
    require(!view.contains(UINT64_MAX - 1, 4) && !view.contains(first + 1, UINT64_MAX),
            "accepted wrapping span");
    heap.free(adjacent);
    require(!view.owns(adjacent, 17) && !view.contains(adjacent, 1) &&
            view.contains(first, 32), "freed span retained");
    require(heap.malloc(1) == adjacent && view.contains(adjacent, 1) &&
            !view.contains(adjacent, 2), "stale extent after reuse");
    heap.free(first);
    heap.free(adjacent);
    heap.free(empty);
    require(heap.malloc(Heap::capacity) == Heap::base && view.contains(Heap::base, Heap::capacity),
            "padding lost on free");
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 128> bytes{};
    uint64_t readable = bytes.size(), writable = bytes.size();
    unsigned reads{}, writes{};

    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        ++reads;
        const auto start = address - Heap::base;
        if (start > readable || out.size() > readable - start) return cpu::CopyResult::unmapped;
        std::copy_n(bytes.data() + start, out.size(), out.data());
        return cpu::CopyResult::ok;
    }

    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> in) override {
        ++writes;
        const auto start = address - Heap::base;
        if (start > writable || in.size() > writable - start) return cpu::CopyResult::protected_access;
        std::copy(in.begin(), in.end(), bytes.data() + start);
        return cpu::CopyResult::ok;
    }
};

void check_realloc() {
    Heap heap;
    Memory memory;
    for (size_t i = 0; i < memory.bytes.size(); ++i) memory.bytes[i] = uint8_t(i + 1);
    const auto original = memory.bytes;
    const auto first = heap.realloc(memory, 0, 17);
    require(first == Heap::base && heap.contains(first, 17), "realloc null");
    auto reject = [&](uint64_t pointer, uint64_t size, std::string_view reason) {
        const auto before = memory.bytes;
        try {
            heap.realloc(memory, pointer, size);
        } catch (const std::runtime_error& e) {
            if (e.what() != reason) throw;
            require(memory.bytes == before, "rejected realloc wrote guest data");
            return;
        }
        throw std::runtime_error("unexpected realloc success");
    };
    reject(0, 0, "unsupported_realloc_zero");
    reject(first, 0, "unsupported_realloc_zero");
    reject(first + 1, 16, "invalid_heap_realloc");
    require(!heap.realloc(memory, first, Heap::capacity) && !heap.realloc(memory, first, UINT64_MAX),
            "oversized replacement");
    require(!memory.reads && !memory.writes && memory.bytes == original && heap.contains(first, 17),
            "failed reservation affected old block");

    memory.readable = 16;
    reject(first, 33, "realloc_read_denied");
    require(!memory.writes && heap.owns(first) && !heap.owns(first + 32), "read failure lost ownership");
    memory.readable = 17;
    memory.writable = 32 + 16;
    reject(first, 33, "realloc_write_denied");
    require(heap.owns(first) && !heap.owns(first + 1) && heap.contains(first, 17) &&
            !heap.owns(first + 32), "replacement leaked");
    memory.writable = 32 + 17;
    const auto grown = heap.realloc(memory, first, 33);
    auto expected = original;
    std::copy_n(original.begin(), 17, expected.begin() + 32);
    require(heap.owns(grown, 33) && !heap.owns(grown, 17) && !heap.owns(first, 17),
            "resize retained old extent");
    require(grown == first + 32 && memory.bytes == expected && !heap.contains(first, 1) &&
            heap.contains(grown, 33), "realloc growth or padding");
    reject(first, 8, "invalid_heap_realloc");

    memory.readable = 32 + 9;
    memory.writable = 9;
    std::fill_n(memory.bytes.begin() + 32, 9, 0xee);
    expected = memory.bytes;
    std::fill_n(expected.begin(), 9, 0xee);
    const auto shrunk = heap.realloc(memory, grown, 9);
    require(shrunk == first && memory.bytes == expected && heap.contains(shrunk, 9) &&
            !heap.contains(shrunk, 10), "realloc shrink");
    reject(grown, 8, "invalid_heap_realloc");
    heap.free(shrunk);
    require(heap.malloc(Heap::capacity) == Heap::base, "realloc leaked space");
}

void check_bounds() {
    Heap heap;
    require(Heap::base == 0x50000000 && Heap::capacity == 16 * 1024 * 1024, "guest heap layout");
    require(!heap.malloc(UINT64_MAX) && !heap.malloc(Heap::capacity + 1), "oversize allocation");
    const auto empty = heap.malloc(0);
    require(empty == Heap::base && !heap.malloc(Heap::capacity), "zero-size reservation");
    const auto tail = heap.malloc(Heap::capacity - 17);
    require(tail == Heap::base + 16 && !heap.malloc(1) && !heap.malloc(0), "heap exhaustion");
    heap.free(tail);
    heap.free(empty);
    require(heap.malloc(Heap::capacity) == Heap::base && !heap.malloc(1), "full heap recovery");

    Heap other;
    reject_free(other, Heap::base);
    require(other.malloc(32) == Heap::base && !heap.malloc(1), "shared allocator state");
    heap = Heap{};
    reject_free(heap, Heap::base);
    require(heap.malloc(Heap::capacity) == Heap::base, "restart retained allocations");
}
}

int main() {
    check_binding("gQX+4GDQjpM#D#E", malloc_binding, free_binding);
    check_binding("tIhsqj0qsFE#D#E", free_binding, malloc_binding);
    check_binding("fJnpuVVBbKk#D#E", operator_new_binding, malloc_binding);
    check_binding("fJnpuVVBbKk#D#E", operator_new_binding, free_binding);
    check_binding("z+P+xCnWLBk#D#E", operator_delete_binding, operator_new_binding);
    check_operator_new();
    check_binding("Y7aJ1uydPMo#D#E", realloc_binding, malloc_binding);
    check_realloc();
    check_first_fit();
    check_contains();
    check_bounds();
}
