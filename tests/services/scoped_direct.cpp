#include "services/scoped_direct.hpp"
#include "scoped_live.hpp"

using namespace ps5;
using services::ScopedDirect;

namespace {
constexpr uint64_t slot = 0x2000, page = 0x4000, capacity = 13824ull << 20;
constexpr uint32_t invalid = 0x80020016, fault = 0x8002000e, exhausted = 0x80020023;
constexpr uint32_t busy = 0x80020010, no_memory = 0x8002000c;

void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("scoped direct check at line " + std::to_string(line));
}

struct Memory final : cpu::GuestMemory {
    uint64_t value{123};
    bool writable{true};
    unsigned writes{};
    cpu::CopyResult read(uint64_t, std::span<uint8_t>) override {
        throw std::runtime_error("unexpected direct read");
    }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> data) override {
        if (address != slot) return cpu::CopyResult::unmapped;
        if (!writable) return cpu::CopyResult::protected_access;
        check(data.size() == 8);
        std::array<uint8_t, 8> bytes{};
        std::copy(data.begin(), data.end(), bytes.begin());
        value = std::bit_cast<uint64_t>(bytes);
        ++writes;
        return cpu::CopyResult::ok;
    }
};

struct Session {
    ScopedDirect pool;
    Memory memory;
    uint64_t allocate(uint64_t length, uint64_t alignment = 0, uint64_t output = slot,
                      uint64_t type = 3) {
        return pool.dispatch("B+vc2AO2Zrc", memory,
                             {.rdi = length, .rsi = alignment, .rdx = type, .rcx = output});
    }
    uint64_t release(uint64_t start, uint64_t length) {
        return pool.dispatch("MBuItvba6z8", memory, {.rdi = start, .rsi = length});
    }
};

template<class F>
void rejects(std::string_view reason, F call) {
    try { call(); }
    catch (const std::runtime_error& e) {
        check(e.what() == reason);
        return;
    }
    throw std::runtime_error("missing direct rejection");
}

void startup_allocations() {
    using runtime::live_profile::Checkpoints;
    auto selected = [](bool automatic, std::vector<std::string> flags) {
        std::vector<char*> argv(3);
        for (auto& flag : flags) argv.push_back(flag.data());
        Checkpoints options;
        check(options.parse(static_cast<int>(argv.size()), argv.data()));
        if (automatic) options.select_direct_allocations();
        return options.automatic_allocations;
    };
    check(selected(true, {}));
    check(!selected(false, {}));
    check(!selected(true, {"--extended-mappings"}));
    check(!selected(true, {"--large-mappings"}));
    check(selected(true, {"--native-checkpoint", "--checkpoint-load", "previous"}));
    check(selected(true, {"--native-checkpoint", "--checkpoint-save", "next", "--checkpoint-after-init"}));
    check(selected(true, {"--checkpoint-observe-from", "1"}));
}

void large_allocations() {
    static_assert(ScopedDirect::max_blocks == 4096);
    constexpr uint64_t block = 4 * page, count = 8192;
    auto fill = [&](Session& s) {
        // Range and main allocations share one physical namespace and limit.
        for (unsigned i = 0; i < 4; ++i)
            check(!s.pool.allocate_range(s.memory, {.rsi=capacity, .rdx=block, .rcx=block, .r8=11, .r9=slot}) &&
                  s.memory.value == i * block);
        for (unsigned i = 4; i < 4096; ++i)
            check(!s.allocate(block, block) && s.memory.value == i * block);
    };
    Session normal;
    fill(normal);
    // An unavailable physical interval still takes precedence over metadata.
    check(normal.pool.allocate_range(normal.memory, {.rsi=block, .rdx=block, .r9=slot}) == exhausted);
    check(normal.allocate(block, 0, slot, 12) == no_memory && normal.memory.writes == 4096 &&
          normal.memory.value == 4095 * block && !normal.pool.contains(4096 * block, block));

    Session large{ScopedDirect::large(), {}};
    fill(large);
    auto unexpected = [](auto&...) { throw std::logic_error("unexpected large checkpoint"); };
    rejects("checkpoint_large_mappings", [&] { large.pool.checkpoint(unexpected); });
    large.memory.writable = false;
    check(large.allocate(block, block) == fault && large.memory.writes == 4096 &&
          !large.pool.contains(4096 * block, block));
    large.memory.writable = true;
    check(!large.allocate(block, 0, slot, 12) && large.memory.value == 4096 * block);
    uint32_t owner{};
    check(large.pool.query_type(4096 * block, block, owner) && owner == 12);
    for (unsigned i = 4097; i < count; ++i)
        check(!large.allocate(block, block) && large.memory.value == i * block);
    check(!large.pool.contains(4095 * block, 2 * block)); // adjacent allocations keep distinct owners

    // Split an allocation above the original limit. The aligned allocator
    // must skip the two-page hole, then a smaller request must reuse it.
    constexpr auto cut = 6000 * block;
    check(!large.release(cut + page, 2 * page));
    check(large.pool.contains(cut, page) && large.pool.contains(cut + 3 * page, page) &&
          !large.pool.contains(cut + page, page));
    check(!large.allocate(block, block) && large.memory.value == count * block);
    check(!large.allocate(2 * page, page, slot, 7) && large.memory.value == cut + page);
    uint32_t type{};
    check(large.pool.query_type(cut + page, 2 * page, type) && type == 7);
    check(large.pool.query_type(cut + 3 * page, page, type) && type == 3);
    check(!large.release(cut, 3 * block) && !large.allocate(3 * block, block) &&
          large.memory.value == cut);
    check(!large.allocate(capacity - (count + 1) * block) && large.memory.value == (count + 1) * block);
    check(large.allocate(page) == exhausted);

    // Pinning tracks guest offsets only. No backing pages are allocated here.
    for (unsigned i = 0; i <= 4096; ++i)
        large.pool.map(i * block, block, [i](uint32_t value) { check(value == (i < 4 ? 11 : i == 4096 ? 12 : 3)); });
    check(large.release(4096 * block, 2 * block) == busy && large.pool.contains(4097 * block, block));
    rejects("overlapping_direct_mapping", [&] { large.pool.map(4096 * block, page, [](uint32_t) {}); });
    check(!large.release(4097 * block, block) && !large.allocate(block, block) &&
          large.memory.value == 4097 * block);
}
}

int main() {
    startup_allocations();
    large_allocations();
    Session s;
    auto& m = s.memory;
    check(s.pool.dispatch("pO96TwzOm5E", m, {}) == capacity);
    rejects("unsupported_scoped_direct", [&] { s.pool.dispatch("other", m, {}); });
    check(s.allocate(0) == invalid && s.allocate(page + 1) == invalid);
    check(s.allocate(page, 0x2000) == invalid && s.allocate(page, page + 1) == invalid);
    check(s.allocate(page, 0, 0) == invalid && s.allocate(page, 0, slot + 1) == fault);
    check(s.allocate(page, 0, UINT64_MAX) == fault);
    check(s.allocate(capacity + page) == exhausted);
    m.writable = false;
    check(s.allocate(capacity) == fault);
    check(!m.writes && m.value == 123 && !s.pool.contains(0, page));
    m.writable = true;
    check(!s.allocate(capacity) && !m.value);
    check(s.pool.dispatch("pO96TwzOm5E", m, {}) == capacity);
    check(s.allocate(page) == exhausted && m.writes == 1);
    check(s.release(UINT64_MAX - page + 1, page) == invalid);
    check(s.release(0, 0) == invalid && s.release(1, page) == invalid);
    check(s.release(0, 1) == invalid && s.release(capacity - page, 2 * page) == invalid);
    check(s.allocate(page) == exhausted);

    // Cutting a hole preserves both sides. Releasing free pages is legal.
    check(!s.release(page, 6 * page) && !s.release(page, page));
    check(!s.allocate(2 * page, 3 * page) && m.value == 3 * page);
    check(!s.allocate(2 * page) && m.value == page);
    check(!s.allocate(2 * page) && m.value == 5 * page);
    check(s.allocate(page, UINT64_MAX - page + 1) == exhausted);
    check(!s.release(0, capacity));
    check(!s.allocate(page, UINT64_MAX - page + 1) && !m.value);
    check(!s.release(0, page));

    check(!s.allocate(5 * page, 0, slot, 0x10000000cull));
    check(!s.allocate(page) && m.value == 5 * page);
    const auto& live = s.pool;
    check(live.contains(0, 5 * page) && live.contains(page, 3 * page));
    check(!live.contains(page, 0) && !live.contains(1, page));
    check(!live.contains(0, page - 1) && !live.contains(4 * page, 2 * page));
    check(!live.contains(UINT64_MAX - page + 1, page));
    check(!live.contains(0, UINT64_MAX - page + 1));
    unsigned calls = 0;
    auto install = [&](uint32_t type) { check(type == 12); ++calls; };
    rejects("invalid_direct_range", [&] { s.pool.map(1, page, install); });
    rejects("invalid_direct_range", [&] { s.pool.map(page, 0, install); });
    rejects("invalid_direct_range", [&] { s.pool.map(capacity, page, install); });
    rejects("invalid_direct_range", [&] { s.pool.map(UINT64_MAX - page + 1, page, install); });
    rejects("invalid_direct_allocation", [&] { s.pool.map(4 * page, 2 * page, install); });
    rejects("invalid_direct_allocation", [&] { s.pool.map(6 * page, page, install); });
    rejects("engine failure", [&] {
        s.pool.map(page, 2 * page, [&](uint32_t) {
            check(s.release(page, page) == busy);
            throw std::runtime_error("engine failure");
        });
    });
    check(!calls);
    s.pool.map(page, 2 * page, install);
    rejects("overlapping_direct_mapping", [&] { s.pool.map(0, 2 * page, install); });
    rejects("overlapping_direct_mapping", [&] { s.pool.map(2 * page, 2 * page, install); });
    check(calls == 1 && s.release(0, capacity) == busy && s.release(2 * page, page) == busy);
    check(!s.allocate(page) && m.value == 6 * page); // No prefix was released.
    check(!s.release(0, page) && !s.release(3 * page, 4 * page));
    check(live.contains(page, 2 * page) && !live.contains(3 * page, page));
    rejects("invalid_direct_allocation", [&] { s.pool.map(3 * page, page, install); });
    check(!s.allocate(2 * page) && m.value == 3 * page);
    check(s.release(page, 2 * page) == busy);

    Session fresh;
    check(!fresh.allocate(capacity) && !fresh.memory.value);
    check(!fresh.release(0, capacity));
    for (size_t i = 0; i < ScopedDirect::max_blocks; ++i)
        check(!fresh.allocate(3 * page) && fresh.memory.value == i * 3 * page);
    check(fresh.allocate(page) == no_memory && fresh.memory.writes == ScopedDirect::max_blocks + 1);
    check(fresh.release(page, page) == no_memory);
    check(!fresh.release(0, 3 * page));
    check(!fresh.allocate(3 * page) && !fresh.memory.value);
}
