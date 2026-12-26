#include "services/scoped_ajm.hpp"

#include <cstring>

using namespace ps5;
namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_ajm_test_failed");
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 64> bytes{};
    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (address > bytes.size() || out.size() > bytes.size() - address) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), bytes.data() + address, out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> in) override {
        if (address > bytes.size() || in.size() > bytes.size() - address) return cpu::CopyResult::unmapped;
        if (address < 32 && address + in.size() > 16) return cpu::CopyResult::protected_access;
        std::memcpy(bytes.data() + address, in.data(), in.size());
        return cpu::CopyResult::ok;
    }
};
}

int main() {
    // AnyPS5 7251c7a8 libSceAjm.native/src/Ajm.cpp:2355-2384.
    constexpr std::array<std::string_view, 7> imports{
        "dl+4eHSzUu4", "MHur6qCsUus", "Q3dyFuwGn64", "Wi7DtlLV+KI",
        "MmpF1XsQiHw", "bkRHEYG6lEM", "pIpGiaYkHkM"};
    static_assert(services::scoped_ajm_nids == imports);
    const auto& [init, finalize, add, remove, batch, map, unmap] = imports;
    constexpr uint32_t invalid = 0x80930005;
    services::ScopedAjm ajm;
    Memory memory;
    memory.bytes.fill(0xa5);
    auto expected = memory.bytes;
    auto call = [&](std::string_view nid, cpu::Registers args, uint64_t result = 0) {
        check(ajm.dispatch(nid, memory, args) == result && memory.bytes == expected);
    };
    auto initialize = [&](uint64_t address, uint32_t id) {
        std::memcpy(expected.data() + address, &id, sizeof(id));
        call(init, {.rdi=UINT64_MAX, .rsi=address});
    };
    auto reject = [&](std::string_view nid, std::string_view reason) {
        try { call(nid, {.rsi=40}); }
        catch (const std::runtime_error& e) {
            check(e.what() == reason && memory.bytes == expected);
            return;
        }
        check(false);
    };
    // Failed writes must preserve every byte and leave the next ID available.
    for (uint64_t address : std::array<uint64_t, 6>{0, 16, 14, 61, 64, UINT64_MAX - 1})
        call(init, {.rsi=address}, invalid);
    initialize(7, 1);
    call(add, {.rdi=1, .rsi=UINT32_MAX, .rdx=1ull << 32}, invalid);
    call(add, {.rdi=1, .rsi=UINT32_MAX, .rdx=1}, invalid);
    call(add, {.rdi=1, .rsi=UINT32_MAX});
    call(remove, {.rdi=1, .rsi=UINT32_MAX, .rdx=UINT64_MAX});
    call(finalize, {.rdi=1});
    call(finalize, {.rdi=1});
    call(init, {.rsi=16}, invalid);
    initialize(60, 2);
    reject("5tOfnaClcqM", "unsupported_scoped_ajm"); // sceAjmBatchStart

    call(map, {.rdi=1, .rsi=0x123400000000, .rdx=2});
    call(unmap, {.rdi=1, .rsi=0x123400000000});
    call(batch, {.rdi=0, .rsi=64, .rdx=32}, invalid);
    for (uint64_t address : std::array<uint64_t, 5>{0, 8, 16, 41, UINT64_MAX - 12})
        call(batch, {.rdi=8, .rsi=64, .rdx=address}, invalid);
    const std::array<uint64_t, 3> info{0x123400000000, 0, 0x100000010};
    std::memcpy(expected.data() + 33, info.data(), sizeof(info));
    call(batch, {.rdi=info[0], .rsi=info[2], .rdx=33});

    uint32_t saved{};
    std::map<uint32_t, std::set<uint32_t>> contexts;
    auto save = [&](uint32_t id, const auto& live) { saved = id; contexts = live; };
    auto load = [&](uint32_t& id, auto& live) { id = saved; live = contexts; };
    ajm.checkpoint(save);
    initialize(32, 3);
    ajm.checkpoint(load);
    initialize(36, 3);
    saved = UINT32_MAX;
    ajm.checkpoint(load);
    initialize(44, UINT32_MAX);
    reject(init, "scoped_ajm_context_exhausted");
}
