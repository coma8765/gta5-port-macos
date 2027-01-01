#include "services/scoped_vm.hpp"

#include <stdexcept>

using namespace ps5;
using services::ScopedVm;
using cpu::CopyResult;

namespace {
constexpr uint64_t slot = 0x1000, page = ScopedVm::page, base = ScopedVm::base;
constexpr uint32_t invalid = 0x80020016, fault = 0x8002000e, exhausted = 0x8002000c;

void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("scoped VM check at line " + std::to_string(line));
}

// Only a single argument slot exists. Reserving even the whole arena must
// never require host backing, guest mapping access or touching those bytes.
struct Memory final : cpu::GuestMemory {
    uint64_t word{};
    bool readable{true}, writable{true};
    size_t writes{};

    CopyResult read(uint64_t address, std::span<uint8_t> bytes) override {
        if (address != slot || bytes.size() != 8) return CopyResult::unmapped;
        if (!readable) return CopyResult::protected_access;
        const auto data = std::bit_cast<std::array<uint8_t, 8>>(word);
        std::copy(data.begin(), data.end(), bytes.begin());
        return CopyResult::ok;
    }

    CopyResult write(uint64_t address, std::span<const uint8_t> bytes) override {
        check(address == slot && bytes.size() == 8);
        if (!writable) return CopyResult::protected_access;
        std::array<uint8_t, 8> data{};
        std::copy(bytes.begin(), bytes.end(), data.begin());
        word = std::bit_cast<uint64_t>(data);
        ++writes;
        return CopyResult::ok;
    }
};
}

int main() {
    for (auto flags : {0x400000u, 0u}) {
        Memory m;
        ScopedVm vm;
        cpu::Registers r{.rdi = slot, .rsi = page, .rcx = flags, .r9 = 4 * page};
        m.word = base + 1;
        auto map = [&](uint32_t result) {
            return vm.map_anywhere(m, r, [&](const auto& fixed) {
                check(fixed.rcx == (flags | 0x10) && fixed.r9 == 4 * page && m.word == base + 4 * page);
                check(vm.contains(m.word, page));
                return result;
            });
        };
        check(map(exhausted) == exhausted && m.word == base + 1 && !vm.contains(base + 4 * page, page));
        m.writable = false;
        check(map(0) == fault && m.word == base + 1);
        m.writable = true;
        check(!map(0) && vm.contains(base + 4 * page, page));
        for (auto rejected : {0x10u, 0x400010u, 0x80u, 0x400001u}) {
            r.rcx = rejected;
            const auto writes = m.writes;
            check(map(0) == invalid && m.writes == writes);
        }
    }
    static_assert(base > (1ull << 32) && ScopedVm::end <= (1ull << 47));
    ScopedVm vm;
    Memory memory;
    auto reserve = [&](uint64_t size, uint64_t alignment = 0, uint32_t flags = 0) {
        return vm.reserve(memory, slot, size, flags, alignment);
    };
    memory.word = 0x1234;
    for (uint64_t bad : std::array<uint64_t, 4>{0, slot + 1, UINT64_MAX, base})
        check(vm.reserve(memory, bad, page, 0, page) == fault);
    memory.readable = false;
    check(reserve(page) == fault);
    memory.readable = true;
    memory.writable = false;
    check(reserve(ScopedVm::capacity) == fault);
    memory.writable = true;
    check(reserve(0) == invalid && reserve(page + 1) == invalid);
    check(reserve(page, 4096) == invalid && reserve(page, 3 * page) == invalid);
    check(reserve(page, 1ull << 63) == exhausted);
    check(reserve(page, 0, 0x80000000) == invalid);
    check(reserve(ScopedVm::capacity + page) == exhausted);
    check(!memory.writes && memory.word == 0x1234);

    check(!reserve(page) && memory.word == base);
    check(vm.contains(base, page) && !vm.contains(base, 0) && !vm.contains(base, 2 * page));
    check(!vm.contains(base + 1, page) && !vm.contains(UINT64_MAX, page));
    check(!reserve(page, 4 * page) && memory.word == base + 4 * page);
    memory.word = 0;
    check(!reserve(3 * page) && memory.word == base + page);
    check(vm.munmap(base, 5 * page) == invalid);
    check(vm.munmap(base + page, page) == invalid);
    check(vm.munmap(base + 1, page) == invalid);
    check(vm.munmap(base, UINT64_MAX) == invalid);
    check(vm.munmap(slot, page) == invalid);
    check(vm.munmap(base, 0) == invalid);
    check(!vm.munmap(base + page, 3 * page));
    check(vm.munmap(base + page, 3 * page) == invalid);

    memory.word = base + 3 * page;
    check(reserve(2 * page, page, 0x90) == exhausted && memory.word == base + 3 * page);
    check(!reserve(page, page, 0x90) && memory.word == base + 3 * page);
    check(reserve(page, page, 0x10) == exhausted);
    memory.word = 0;
    check(!reserve(2 * page) && memory.word == base + page);
    memory.word = slot;
    check(reserve(page, page, 0x10) == invalid);
    memory.word = 0x400000;
    check(reserve(page, page, 0x90) == exhausted);
    memory.word = UINT64_MAX - page + 1;
    check(reserve(page, page, 0x90) == invalid);
    memory.word = ScopedVm::end - page;
    check(reserve(2 * page, page, 0x90) == exhausted);
    check(!reserve(page, page, 0x90) && memory.word == ScopedVm::end - page);

    ScopedVm second;
    memory.word = 0;
    check(second.munmap(base, page) == invalid);
    check(!second.reserve(memory, slot, ScopedVm::capacity, 0, 0) && memory.word == base);
    check(second.reserve(memory, slot, page, 0, 0) == exhausted);
    std::array<uint8_t, 8> bytes{};
    check(memory.read(base, bytes) == CopyResult::unmapped);
    check(!second.munmap(base, ScopedVm::capacity));
    check(!vm.munmap(base, page));

    constexpr uint64_t hint = 64ull << 30, length = 512ull << 30, alignment = 2ull << 20;
    static_assert(hint + length == (576ull << 30) && hint + length <= ScopedVm::end);
    memory.word = hint;
    check(!second.reserve(memory, slot, length, 0, alignment) && memory.word == hint);
    check(second.reserve(memory, slot, length, 0x90, alignment) == exhausted);
    check(memory.read(hint, bytes) == CopyResult::unmapped);
    check(memory.read(hint + length - bytes.size(), bytes) == CopyResult::unmapped);
    check(!second.reserve(memory, slot, page, 0, alignment) && memory.word == hint + length);
    check(second.munmap(hint, length - page) == invalid);
    check(!second.munmap(hint, length));
    check(!second.munmap(hint + length, page));
    memory.word = hint;
    check(!second.reserve(memory, slot, length, 0x90, alignment) && memory.word == hint);
    check(!second.munmap(hint, length));
    memory.word = hint + page;
    check(!second.reserve(memory, slot, page, 0, alignment) && memory.word == hint + alignment);
    check(!second.munmap(hint + alignment, page));
    memory.word = UINT64_MAX;
    check(!second.reserve(memory, slot, page, 0, 0) && memory.word == hint);
    check(!second.munmap(hint, page));

    for (size_t i = 0; i < ScopedVm::max_ranges; ++i)
        check(!second.reserve(memory, slot, page, 0, 0) && memory.word == base + i * page);
    check(second.reserve(memory, slot, page, 0, 0) == exhausted);

    // Preserve the old 256-record prefix and count, then transfer only the
    // extra live ranges. Round-trip a full table and reuse a high slot.
    static_assert(ScopedVm::max_ranges > 256);
    std::array<uint64_t, 2 * ScopedVm::max_ranges + 1> records{};
    size_t cursor{};
    auto save = [&](const auto& item) {
        if constexpr (requires { item.start; }) {
            records.at(cursor++) = item.start;
            records.at(cursor++) = item.end;
        } else records.at(cursor++) = item;
    };
    second.checkpoint(save);
    check(cursor == records.size() && records[512] == ScopedVm::max_ranges);
    ScopedVm restored;
    cursor = 0;
    auto load = [&](auto& item) {
        if constexpr (requires { item.start; }) {
            item.start = records.at(cursor++);
            item.end = records.at(cursor++);
        } else item = records.at(cursor++);
    };
    restored.checkpoint(load);
    const auto last = base + (ScopedVm::max_ranges - 1) * page;
    check(restored.contains(last, page) && !restored.munmap(last, page));
    check(!restored.reserve(memory, slot, page, 0, 0) && memory.word == last);
    check(!second.munmap(base, page));
    memory.word = 0;
    check(!second.reserve(memory, slot, page, 0, 0) && memory.word == base);
}
