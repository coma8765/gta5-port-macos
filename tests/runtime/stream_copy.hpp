#pragma once
#include "runtime/stream_copy.hpp"
#include "services/memory.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <stdexcept>

inline void test_stream_copy() {
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr uint64_t bias = 0x800000, sp = 0x100008, base = services::DirectMemory::base;
    constexpr uint64_t size = 38 * 65536, limit = 300 * 8192;
    constexpr uint64_t storage = bias + 0x2272580, pool = storage + 0x8a0080;
    constexpr uint64_t node = pool + 5 * 0x2080, head = pool + 0x261600;
    constexpr uint32_t bytes = 768;
    PlatformCall site{Service::copy, 0x4040, bias + 0x1234, sp, base, bias + 0x2d77938,
                      size, bias + 0x2d77638};
    site.parent_return = bias + 0x100a38;
    cpu::Exit exit{cpu::Reason::service, {.rip = site.trap_pc + 1, .rsp = sp, .rdi = base,
        .rsi = node, .rdx = bytes, .rbp = sp + 0x48}, {}, site.trap_pc};
    auto engine = cpu::unicorn();
    auto& memory = engine->memory();
    engine->map(sp - 8, 4096, 6);
    engine->map(node & ~uint64_t{4095}, 16384, 6);
    engine->map(head & ~uint64_t{4095}, 4096, 6);
    engine->map(site.source & ~uint64_t{4095}, 4096, 6);
    services::DirectMemory direct;
    direct.allocate(memory, size, 65536, 12, sp + 0x100);
    direct.map_named(memory, sp + 0x108, size, 0x32, 0, 0, 65536, sp + 0x110,
                     [&](uint64_t address, auto data) { engine->map(address, data.size(), 6); });
    auto put = [&](uint64_t address, auto value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    put(site.source, storage);
    put(site.options, base);
    put(head, node);
    put(pool + 0x261950, 6u);
    put(node + 0x2008, bytes);
    put(sp, site.return_pc);
    put(sp + 0x10, node);
    put(sp + 0x20, base);
    put(sp + 0x2c, 32u);
    put(sp + 0x30, base);
    put(sp + 0x38, pool);
    put(sp + 0x48, sp + 0x68);
    put(sp + 0x50, site.parent_return);
    put(sp + 0x60, base);
    std::array<uint8_t, bytes> data{};
    for (size_t i = 0; i < data.size(); ++i) data[i] = uint8_t(1 + 17 * i);
    engine->write(node, data);
    std::array<uint8_t, bytes + 1> sentinel{}, result{};
    sentinel.fill(0xa5);
    engine->write(base, sentinel);

    MainCall::StreamLayout layout{storage, pool - storage};
    auto select = [&] { return stream_copy(site, layout, exit, direct, *engine); };
    auto reject = [&] {
        if (select()) throw std::runtime_error("invalid stream copy accepted");
    };
    reject(); // CPU mapping alone is insufficient.
    engine->protect_data(base, size, 6);
    if (stream_copy(site, layout, exit, services::DirectMemory{}, *engine))
        throw std::runtime_error("unowned stream mapping");
    auto mutate = [&](uint64_t address, auto value, auto original) {
        put(address, value);
        reject();
        put(address, original);
    };
    mutate(sp + 0x48, sp + 0x78, sp + 0x68);
    mutate(sp + 0x50, site.parent_return + 1, site.parent_return);
    mutate(sp + 0x2c, 16u, 32u);
    mutate(sp + 0x18, 53u, 0u);
    mutate(sp + 0x1c, 1u, 0u);
    mutate(site.options, base + 32, base);
    mutate(site.source, storage + 32, storage);
    mutate(sp + 0x38, pool + 32, pool);
    // Relocate the storage root independently of its pointer slot and pool.
    constexpr uint64_t alternate = storage + 0x1000;
    layout = {alternate, pool - alternate};
    reject(); // The saved pool still matches, but the root does not.
    put(site.source, alternate);
    if (!select()) throw std::runtime_error("relocated stream layout rejected");
    constexpr uint64_t high_root = UINT64_MAX - 0xfff;
    put(site.source, high_root);
    layout = {high_root, 0x1000 + pool};
    reject(); // Wrapped offset would reproduce the original pool.
    layout = {storage, pool - storage};
    put(site.source, storage);
    mutate(head, uint64_t{0}, node);
    mutate(pool + 0x261950, 5u, 6u);
    mutate(pool + 0x261950, 301u, 6u);
    for (auto length : {0u, bytes - 1, 0x2020u}) {
        exit.state.rdx = length;
        mutate(node + 0x2008, length, bytes);
    }
    exit.state.rdx = bytes + 32;
    reject(); // Valid length, but different from the saved size.
    exit.state.rdx = bytes;
    exit.state.rsi = head;
    put(sp + 0x10, head);
    mutate(head, head, node);
    exit.state.rsi = node;
    put(sp + 0x10, node);
    constexpr uint64_t previous = node - 0x2080;
    put(head, previous);
    put(previous + 0x2000, node);
    if (!select()) throw std::runtime_error("linked stream node rejected");
    mutate(previous + 0x2000, previous, node);
    mutate(previous + 0x2000, node - 32, node);
    put(head, node);
    constexpr uint32_t last_cursor = (limit - bytes) / 32;
    for (uint32_t cursor : {last_cursor + 1, uint32_t(limit / 32), uint32_t(size / 32), UINT32_MAX}) {
        exit.state.rdi = base + uint64_t{cursor} * 32;
        put(sp + 0x20, exit.state.rdi);
        mutate(sp + 0x1c, cursor, 0u);
    }
    exit.state.rdi = base + limit - bytes;
    put(sp + 0x20, exit.state.rdi);
    put(sp + 0x1c, last_cursor);
    const auto last = select();
    if (!last || last->output != exit.state.rdi) throw std::runtime_error("last valid stream cursor");
    exit.state.rdi = base;
    put(sp + 0x20, base);
    put(sp + 0x1c, 0u);
    if (memory.read(base, result) != cpu::CopyResult::ok || result != sentinel)
        throw std::runtime_error("stream validation changed destination");
    const auto copy = select();
    if (!copy || copy->output != base || copy->source != node || copy->length != bytes ||
        services::guest_memcpy(memory, copy->output, copy->source, copy->length) != base ||
        memory.read(base, result) != cpu::CopyResult::ok || result.back() != sentinel.back() ||
        !std::equal(data.begin(), data.end(), result.begin()))
        throw std::runtime_error("stream copy mismatch");
}
