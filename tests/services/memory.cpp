#include "services/memory.hpp"

#include <algorithm>
#include <cstring>
#include <numeric>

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
    b.required = {"libc.prx", 0x209, "257/1", loader::SymbolKind::function, symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    b.decision = loader::BindingDecision::bound;
    require(accept(b, trap) && !other(b, trap), "wrong memory service");
    require(!accept(b, trap + 1), "wrong trap");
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
    b.required = b.selected->identity;
    b.symbol.back() = b.required.identifier.back() = b.selected->identity.identifier.back() = '?';
    require(!accept(b, trap), "invalid library qualifier");
}

struct Memory final : cpu::GuestMemory {
    std::vector<uint8_t> bytes = std::vector<uint8_t>(64);
    size_t writable_end = 56;
    uint64_t base{};
    unsigned reads{}, writes{};

    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        ++reads;
        if (address < base || address - base > bytes.size() || out.size() > bytes.size() - (address - base))
            return cpu::CopyResult::unmapped;
        std::copy_n(bytes.data() + (address - base), out.size(), out.data());
        return cpu::CopyResult::ok;
    }

    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> in) override {
        ++writes;
        if (address < base || address - base > writable_end || in.size() > writable_end - (address - base))
            return cpu::CopyResult::protected_access;
        std::copy(in.begin(), in.end(), bytes.data() + (address - base));
        return cpu::CopyResult::ok;
    }
};

void check_transfer(bool copy) {
    auto call = copy ? guest_memcpy : guest_memmove;
    Memory memory;
    std::iota(memory.bytes.begin(), memory.bytes.end(), uint8_t{0});
    const auto original = memory.bytes;
    auto reject = [&](uint64_t dst, uint64_t src, uint64_t length, std::string_view reason) {
        try {
            call(memory, dst, src, length);
        } catch (const std::runtime_error& e) {
            if (e.what() != reason) throw;
            require(memory.bytes == original, "partial transfer on failure");
            return;
        }
        throw std::runtime_error("unexpected transfer success");
    };

    require(call(memory, UINT64_MAX, 0, 0) == UINT64_MAX, "empty transfer return");
    reject(1, 2, 1048577, copy ? "memcpy_limit" : "memmove_limit");
    reject(2, 1, UINT64_MAX, copy ? "memcpy_limit" : "memmove_limit");
    if (copy) {
        reject(9, 8, 8, "memcpy_overlap");
        reject(8, 9, 8, "memcpy_overlap");
    }
    require(!memory.reads && !memory.writes, "unnecessary guest access");
    for (uint64_t src : std::array<uint64_t, 3>{0, 57, UINT64_MAX - 2})
        reject(16, src, 8, copy ? "memcpy_read_denied" : "memmove_read_denied");
    require(!memory.writes, "write after failed read");
    for (uint64_t dst : std::array<uint64_t, 3>{0, 49, UINT64_MAX - 2})
        reject(dst, 16, 8, copy ? "memcpy_write_denied" : "memmove_write_denied");
    reject(57, 57, 8, copy ? "memcpy_read_denied" : "memmove_read_denied");
    reject(49, 49, 8, copy ? "memcpy_write_denied" : "memmove_write_denied");

    for (unsigned dst : {8, 9, 16, 23, 24, 48}) {
        if (copy && dst != 16 && dst > 8 && dst < 24) continue;
        auto expected = original;
        std::memmove(expected.data() + dst, expected.data() + 16, 8);
        memory.bytes = original;
        memory.reads = memory.writes = 0;
        require(call(memory, dst, 16, 8) == dst && memory.bytes == expected, "wrong transfer");
        require(memory.reads == 1 && memory.writes == 1, "split guest access");
    }

    constexpr size_t limit = 1024 * 1024;
    memory.bytes.resize(2 * limit + 1);
    memory.writable_end = memory.bytes.size();
    memory.bytes[limit] = 0x4b;
    require(call(memory, 1 + limit, 1, limit) == 1 + limit && memory.bytes.back() == 0x4b,
            "transfer at size limit");
}

void check_bulk_copy(size_t length) {
    Memory memory;
    const size_t dst = 1, src = length + 2;
    memory.bytes.assign(src + length + 1, 0xa5);
    memory.writable_end = dst + length;
    std::iota(memory.bytes.begin() + src, memory.bytes.begin() + src + length, uint8_t{0});
    auto expected = memory.bytes;
    auto reject = [&](size_t to, size_t from, size_t count, std::string_view reason) {
        try {
            guest_bulk_memcpy(memory, to, from, count);
        } catch (const std::runtime_error& e) {
            if (e.what() != reason) throw;
            require(memory.bytes == expected, "partial bulk transfer on failure");
            return;
        }
        throw std::runtime_error("unexpected bulk transfer success");
    };

    require(guest_bulk_memcpy(memory, dst, 0, 0) == dst, "empty bulk copy");
    reject(dst, src, 2 * 1024 * 1024 + 1, "memcpy_limit");
    reject(dst, dst + length - 1, length, "memcpy_overlap");
    reject(dst + length - 1, dst, length, "memcpy_overlap");
    require(!memory.reads && !memory.writes, "unnecessary bulk access");
    reject(dst, src + 2, length, "memcpy_read_denied"); // last byte unmapped
    require(!memory.writes, "bulk write after failed read");
    reject(dst + 1, src, length, "memcpy_write_denied"); // last byte protected
    reject(src, src, length, "memcpy_write_denied");
    require(guest_bulk_memcpy(memory, dst, dst, length) == dst && memory.bytes == expected,
            "bulk self-copy changed memory");

    memory.reads = memory.writes = 0;
    std::copy_n(expected.data() + src, length, expected.data() + dst);
    require(guest_bulk_memcpy(memory, dst, src, length) == dst && memory.bytes == expected,
            "bulk copy changed guards or source");
    require(memory.reads == 1 && memory.writes == 1, "split bulk access");
}

void check_bulk_zero(size_t length) {
    Memory memory;
    memory.bytes.assign(length + 2, 0xa5);
    memory.writable_end = length;
    const auto original = memory.bytes;
    auto reject = [&](uint64_t dst, uint64_t count, std::string_view reason) {
        try {
            guest_bulk_zero(memory, dst, count);
        } catch (const std::runtime_error& e) {
            if (e.what() != reason) throw;
            require(memory.bytes == original, "partial zero fill on failure");
            return;
        }
        throw std::runtime_error("unexpected zero fill success");
    };
    require(guest_bulk_zero(memory, 1, 0) == 1, "empty zero fill");
    reject(1, 8 * 1024 * 1024 + 1, "memset_limit");
    reject(0, length, "memset_write_denied");
    reject(0, 0, "memset_write_denied");
    require(!memory.writes, "unexpected zero fill access");
    reject(1, length, "memset_write_denied"); // final byte protected
    ++memory.writable_end;
    memory.writes = 0;
    require(guest_bulk_zero(memory, 1, length) == 1, "zero fill return");
    require(memory.bytes.front() == 0xa5 && memory.bytes.back() == 0xa5 &&
            std::all_of(memory.bytes.begin() + 1, memory.bytes.end() - 1,
                        [](uint8_t byte) { return !byte; }), "zero fill or guard bytes");
    require(!memory.reads && memory.writes == 1, "split zero fill");
}

void check_memset() {
    Memory memory;
    std::fill(memory.bytes.begin(), memory.bytes.end(), uint8_t{0xa5});
    const auto original = memory.bytes;
    require(guest_memset(memory, 1, 0x1aa, 0) == 1, "empty memset return");
    require(memory.bytes == original && memory.writes == 1, "empty memset effect");
    memory.writes = 0;
    require(guest_memset(memory, 8, 0x1aa, 8) == 8, "memset return");
    require(std::all_of(memory.bytes.begin() + 8, memory.bytes.begin() + 16,
                        [](uint8_t byte) { return byte == 0xaa; }), "low-byte memset");
    require(memory.bytes[7] == 0xa5 && memory.bytes[16] == 0xa5 && memory.writes == 1,
            "memset guards or split write");
    auto reject = [&](uint64_t dst, uint64_t value, uint64_t length, std::string_view reason) {
        const auto before = memory.bytes;
        try {
            guest_memset(memory, dst, value, length);
        } catch (const std::runtime_error& e) {
            if (e.what() != reason) throw;
            require(memory.bytes == before, "partial memset on failure");
            return;
        }
        throw std::runtime_error("unexpected memset success");
    };
    reject(8, 0, 1048577, "memset_limit");
    reject(49, 0, 8, "memset_write_denied");
    reject(UINT64_MAX - 2, 0, 8, "memset_write_denied");
}

void check_owned_memset() {
    constexpr uint64_t length = 1'700'688;
    Heap heap;
    const auto block = heap.malloc(length + 1);
    const auto next = heap.malloc(length);
    require(block == Heap::base && next, "invalid heap fixture");
    Memory memory;
    memory.base = block;
    memory.bytes.assign(2 * length + Heap::alignment * 2, 0xa5);
    memory.writable_end = memory.bytes.size();
    auto reject = [&](uint64_t addr, uint64_t value, std::string_view reason) {
        const auto before = memory.bytes;
        try {
            guest_owned_memset(memory, heap, addr, value, length);
        } catch (const std::runtime_error& e) {
            if (e.what() != reason) throw;
            require(memory.bytes == before, "partial checked bulk zero");
            return;
        }
        throw std::runtime_error("unexpected checked bulk zero success");
    };
    reject(block + 1, 1, "memset_limit");
    reject(block + 2, 0, "memset_limit"); // End enters allocator padding.
    heap.free(next);
    reject(next, 0, "memset_limit");
    require(!memory.writes, "access before heap validation");
    memory.writable_end = length;
    reject(block + 1, 0, "memset_write_denied");
    memory.writable_end = memory.bytes.size();
    memory.writes = 0;
    require(guest_owned_memset(memory, heap, block + 1, 0, length) == block + 1,
            "checked bulk zero returned wrong destination");
    require(memory.bytes.front() == 0xa5 && memory.bytes[length + 1] == 0xa5 &&
            std::all_of(memory.bytes.begin() + 1, memory.bytes.begin() + 1 + length,
                        [](uint8_t value) { return value == 0; }) &&
            memory.writes == 1, "checked bulk zero changed guards or used multiple writes");
}
}

int main() {
    check_binding("Q3VBxCXhUHs#B#C", memcpy_binding, memmove_binding);
    check_binding("+P6FRGH4LfA#B#C", memmove_binding, memcpy_binding);
    check_binding("8zTFvBIAIN8#B#C", memset_binding, memcpy_binding);
    check_transfer(true);
    check_transfer(false);
    check_bulk_copy(1'804'288);
    check_bulk_copy(2 * 1024 * 1024);
    check_bulk_zero(4'634'048);
    check_bulk_zero(8 * 1024 * 1024);
    check_memset();
    check_owned_memset();
}
