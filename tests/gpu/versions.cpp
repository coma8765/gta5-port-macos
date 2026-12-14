#include "gpu/resource_versions.hpp"

#include <algorithm>
#include <iostream>
#include <string_view>

using namespace ps5::gpu;

namespace {
constexpr Address base = 0x100002000;

void check(bool ok) {
    if (!ok) throw std::runtime_error("resource version mismatch");
}

void reject(auto operation, std::string_view reason) {
    try {
        operation();
    } catch (const Error& e) {
        if (e.reason != reason) throw;
        return;
    }
    throw std::runtime_error("unsafe resource access accepted");
}

auto barrier() {
    // Runtime surface variant. Label = 0x1018 in the NOP.
    Word words[]{
        0xc0004600, 0x410, 0xc0004600, 46,
        0xc0081000, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0xc0033700, 0x100200, 0x1018, 0, 0,
        0xc0064900, 0x52d, 0x20010000, 0x1018, 0, 1, 0, 0,
        0xc0027904, 0x342, 0xc8010000, 0x1018,
        0xc0053c00, 0x13, 0x1018, 0, 1, UINT32_MAX, 0x19,
        0xc0017904, 0x342, 0xc8000000,
        0xc0065800, 0x80000000, 1, 0, 0x10, 0, 0x19, 0x9000,
        0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x320
    };
    return CommandReducer{}.reduce_ordered({words, {}}, 0x1000);
}

void test_label_alias() {
    const auto events = barrier();
    std::array<uint8_t, 4> bytes{};
    for (Address start : {0x1015, 0x1018, 0x101b, 0x1014, 0x101c}) {
        Snapshot ranges[]{{start, bytes}};
        ResourceVersions versions(ranges);
        for (const auto& item : events) {
            const auto& event = std::get<SyncEvent>(item);
            if (event.kind == SyncOp::write_data && start > 0x1014 && start < 0x101c) {
                reject([&]{ versions.apply(event); }, "sync_label_alias");
                reject([&]{ versions.apply(event); }, "sync_label_alias");
                reject([&]{ versions.finish(); }, "incomplete_sync");
                break;
            }
            versions.apply(event);
        }
        if (start == 0x1014 || start == 0x101c) versions.finish();
        check(std::ranges::equal(versions.readback(start, 4).bytes(), bytes));
    }
}

void test_subranges() {
    std::array<uint8_t, 8> bytes{1,2,3,4,5,6,7,8};
    Snapshot resources[]{{base, bytes}};
    ResourceVersions session(resources);
    const auto first = session.read(base, 8);
    const auto alias = session.read(base + 1, 3);
    check(first.allocation == base && alias.address == base + 1 && alias.allocation == base &&
          alias.generation == first.generation && alias.version == first.version);
    bytes.fill(0);
    check(session.read(base, 1).bytes()[0] == 1);
    session.replace(base + 2, std::array<uint8_t, 2>{22,33});
    const auto changed = session.read(base + 1, 3);
    check(changed.generation == first.generation && changed.version > first.version);
    check(session.read(base, 2).version == first.version);
    check(session.read(base + 4, 4).version == first.version);
    check(std::ranges::equal(alias.bytes(), std::array{2,3,4}));
    check(std::ranges::equal(changed.bytes(), std::array{2,22,33}));

    // Two disjoint subranges may finish out of order. Neither completion
    // makes data visible to another shader before the matching global acquire.
    auto a = session.begin_write(base + 1, 3);
    auto b = session.begin_write(base + 6, 2);
    reject([&]{ session.read(base, 2); }, "pending_resource");
    reject([&]{ session.readback(base + 3, 1); }, "pending_resource");
    reject([&]{ session.begin_write(base + 2, 4); }, "pending_resource");
    reject([&]{ session.replace(base, bytes); }, "pending_resource");
    session.replace(base + 4, std::array<uint8_t, 1>{66});
    check(session.read(base + 4, 1).bytes().front() == 66);
    reject([&]{ session.complete(b, bytes); }, "resource_size");
    session.complete(b, std::array<uint8_t, 2>{77,88});
    check(session.readback(base + 6, 1).bytes().front() == 77);
    reject([&]{ session.read(base + 6, 1); }, "missing_acquire");
    reject([&]{ session.begin_write(base + 6, 1); }, "missing_acquire");
    reject([&]{ session.finish(); }, "pending_resource");
    const auto sync = barrier();
    reject([&]{ session.apply(std::get<SyncEvent>(sync.front())); }, "sync_incomplete");
    session.complete(a, std::array<uint8_t, 3>{99,100,101});
    reject([&]{ session.complete(a, bytes); }, "stale_resource_write");
    session.finish(); // Host readback alone requires completion.
    const std::array expected{1,99,100,101,66,6,77,88};
    check(std::ranges::equal(session.readback(base, 8).bytes(), expected));
    for (const auto& item : sync) {
        reject([&]{ session.read(base, 8); }, "missing_acquire");
        session.apply(std::get<SyncEvent>(item));
    }
    session.finish();
    check(std::ranges::equal(session.read(base, 8).bytes(), expected));
    check(std::ranges::equal(first.bytes(), std::array{1,2,3,4,5,6,7,8}));
}

void test_generation() {
    std::array<uint8_t, 4> bytes{1,2,3,4};
    Snapshot resources[]{{base, bytes}};
    ResourceVersions original(resources), restarted(resources);
    auto first = original.read(base, bytes.size());
    auto stale = original.begin_write(base, bytes.size());
    auto current = restarted.begin_write(base, bytes.size());
    reject([&]{ restarted.complete(stale, bytes); }, "stale_resource_write");
    restarted.complete(current, bytes);
    original.unmap(base);
    reject([&]{ original.read(base, 1); }, "missing_range");
    bytes.fill(42);
    original.map({base, bytes});
    auto next = original.read(base, 1);
    check(first.generation != next.generation && next.bytes()[0] == 42 && first.bytes()[0] == 1);
    reject([&]{ original.complete(stale, bytes); }, "stale_resource_write");
    original.finish();
}

void test_bounds() {
    std::array<uint8_t, 4> bytes{};
    Snapshot resources[]{{base + 4, bytes}, {base, bytes}, {UINT64_MAX - 3, bytes}};
    ResourceVersions versions(resources);
    check(versions.read(UINT64_MAX, 1).bytes().size() == 1);
    reject([&]{ versions.read(UINT64_MAX, 2); }, "range_overflow");
    reject([&]{ versions.read(base + 1, 4); }, "missing_range");
    reject([&]{ versions.read(base, 0); }, "empty_resource");
    reject([&]{ versions.map({base - 1, bytes}); }, "overlapping_snapshot");
    std::vector<uint8_t> large(max_submission_bytes);
    reject([&]{ versions.map({base + 8, large}); }, "resource_limit");
    std::vector<ResourceView> held;
    for (unsigned i = 0; i < max_submission_resources; ++i) held.push_back(versions.read(base, 1));
    reject([&]{ versions.read(base, 1); }, "resource_limit");
    held.clear();
    check(versions.read(base, 1).address == base);

    Snapshot full[]{{base, large}};
    ResourceVersions limited(full);
    for (unsigned i = 0; i < 4; ++i) held.push_back(limited.read(base, large.size()));
    reject([&]{ limited.read(base, 1); }, "resource_limit");
    held.clear();
    // Saturate the interval bound and verify that failed splits do not
    // consume a write or prevent a later coalescing update.
    for (unsigned i = 0; i < 4095; ++i) limited.replace(base + i, std::array<uint8_t, 1>{1});
    reject([&]{ limited.begin_write(base + 4095, 1); }, "resource_limit");
    check(limited.read(base + 4095, 1).bytes()[0] == 0);
    limited.replace(base, large);
    check(limited.read(base + 10, 1).bytes()[0] == 0);
}

void test_acquire_coverage() {
    std::array<uint8_t, 4> bytes{};
    Snapshot low[]{{254, bytes}};
    ResourceVersions versions(low);
    auto write = versions.begin_write(254, 4);
    versions.complete(write, bytes);
    const auto events = barrier();
    for (const auto& item : std::span(events).first(events.size() - 1))
        versions.apply(std::get<SyncEvent>(item));
    reject([&]{ versions.begin_write(254, 1); }, "sync_order");
    reject([&]{ versions.apply(std::get<SyncEvent>(events.back())); }, "sync_acquire_range");
    reject([&]{ versions.finish(); }, "incomplete_sync");
    reject([&]{ versions.read(254, 4); }, "missing_acquire");
}
}

int main() try {
    test_label_alias();
    test_subranges();
    test_generation();
    test_bounds();
    test_acquire_coverage();
} catch (const Error& e) {
    std::cerr << e.reason << " offset=" << e.offset << '\n';
    return 1;
}
