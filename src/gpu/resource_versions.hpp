#pragma once
#include "gpu/submission.hpp"
#include "gpu/sync.hpp"

#include <algorithm>
#include <map>

namespace ps5::gpu {
// A view owns the bytes seen at binding time. A later write or a new
// allocation at the same guest address cannot change an earlier draw.
class ResourceView {
    friend class ResourceVersions;
    using Bytes = std::vector<uint8_t>;
    std::shared_ptr<const Bytes> storage;
    ResourceView() = default;
public:
    Address allocation, address;
    uint64_t generation, version;
    std::span<const uint8_t> bytes() const { return *storage; }
};

// Serial replay of one PS5S capture. A disjoint snapshot is one backing
// allocation. Its subviews can alias, but PS5S v1 does not identify aliases
// between different guest addresses or carry state across submissions.
class ResourceVersions {
    static constexpr std::size_t max_intervals = 4096;
    enum class Stage { visible, pending, completed, released };
    struct Ticket {
        const ResourceVersions* owner;
        Address address;
        std::size_t size;
    };
    struct Interval {
        std::size_t begin, end; // allocation-relative, half-open
        uint64_t version;
        Stage stage;
        std::shared_ptr<const Ticket> writer;
    };
    struct Allocation {
        uint64_t generation;
        std::vector<uint8_t> bytes;
        std::vector<Interval> intervals;
    };

    std::map<Address, Allocation> allocations;
    std::vector<std::weak_ptr<const ResourceView::Bytes>> views;
    std::size_t allocated{}, intervals{};
    uint64_t serial{};
    SyncState sync;

    static void check_range(Address address, std::size_t size) {
        if (!size) throw Error{"empty_resource", 0, address, 0, "resource"};
        if (size - 1 > UINT64_MAX - address)
            throw Error{"range_overflow", 0, address, size, "resource"};
    }
    auto locate(Address address, std::size_t size) {
        check_range(address, size);
        auto it = allocations.upper_bound(address);
        if (it != allocations.begin()) {
            --it;
            const auto offset = address - it->first;
            const auto length = it->second.bytes.size();
            if (offset < length && size <= length - offset) return it;
        }
        throw Error{"missing_range", 0, address, size, "resource"};
    }

    // A view spanning multiple versions uses its latest writer as the change
    // stamp. Checking all overlapping intervals is still necessary for hazards.
    static uint64_t ready(const Allocation& a, Address address, std::size_t offset,
                          std::size_t size, bool host) {
        uint64_t version = 0;
        for (const auto& part : a.intervals) {
            if (part.end <= offset || part.begin >= offset + size) continue;
            if (part.stage == Stage::pending) throw Error{"pending_resource", 0, address, size, "resource"};
            if (!host && part.stage != Stage::visible)
                throw Error{"missing_acquire", 0, address, size, "resource"};
            version = std::max(version, part.version);
        }
        return version;
    }

    ResourceView snapshot(Address address, std::size_t size, bool host) {
        const auto& [base, a] = *locate(address, size);
        const auto offset = address - base;
        const auto version = ready(a, address, offset, size, host);
        std::erase_if(views, [](const auto& v){ return v.expired(); });
        auto retained = size;
        for (const auto& view : views)
            if (const auto pinned = view.lock()) retained += pinned->size();
        if (views.size() >= max_submission_resources || retained > 4 * max_submission_bytes)
            throw Error{"resource_limit", 0, address, size, "resource"};
        ResourceView view;
        view.allocation = base;
        view.address = address;
        view.generation = a.generation;
        view.version = version;
        const auto start = a.bytes.begin() + offset;
        view.storage = std::make_shared<const ResourceView::Bytes>(start, start + size);
        views.push_back(view.storage);
        return view;
    }

    // Split only the intervals touched by this write. Never mutate a pending
    // writer's interval, including when another part of the allocation changes.
    std::span<uint8_t> edit(Address address, std::size_t size, std::shared_ptr<const Ticket> writer) {
        if (sync.active()) throw Error{"sync_order", 0, address, size, "resource"};
        auto& [base, a] = *locate(address, size);
        const auto begin = address - base, end = begin + size;
        ready(a, address, begin, size, false);
        std::vector<Interval> updated;
        for (const auto& part : a.intervals) {
            if (part.end <= begin || part.begin >= end) {
                updated.push_back(part);
                continue;
            }
            if (part.begin < begin)
                updated.push_back({part.begin, begin, part.version, Stage::visible, {}});
            if (part.begin <= begin)
                updated.push_back({begin, end, serial + 1, writer ? Stage::pending : Stage::visible, writer});
            if (part.end > end)
                updated.push_back({end, part.end, part.version, Stage::visible, {}});
        }
        const auto total = intervals - a.intervals.size() + updated.size();
        if (total > max_intervals) throw Error{"resource_limit", 0, address, size, "resource"};
        intervals = total;
        a.intervals.swap(updated);
        ++serial;
        return std::span(a.bytes).subspan(begin, size);
    }

    bool pending() const {
        for (const auto& [base, a] : allocations)
            for (const auto& part : a.intervals)
                if (part.stage == Stage::pending) return true;
        return false;
    }

public:
    // Only the allocation interval owns a live ticket. Consumption, unmapping
    // or destroying the session makes all copies of its handle stale.
    class WriteToken {
        friend class ResourceVersions;
        std::weak_ptr<const Ticket> ticket;
        explicit WriteToken(const std::shared_ptr<const Ticket>& t) : ticket(t) {}
    };

    explicit ResourceVersions(std::span<const Snapshot> resources) {
        for (const auto& r : resources) map(r);
    }
    ResourceVersions(const ResourceVersions&) = delete;
    ResourceVersions& operator=(const ResourceVersions&) = delete;

    void map(Snapshot resource) {
        const auto [base, data] = resource;
        if (sync.active()) throw Error{"sync_order", 0, base, data.size(), "resource"};
        check_range(base, data.size());
        if (allocations.size() == max_submission_resources ||
            data.size() > max_submission_bytes - allocated || intervals == max_intervals)
            throw Error{"resource_limit", 0, base, data.size(), "resource"};
        for (const auto& [other, a] : allocations)
            if (base < other ? other - base < data.size() : base - other < a.bytes.size())
                throw Error{"overlapping_snapshot", 0, base, data.size(), "resource"};
        Allocation allocation{serial + 1, {data.begin(), data.end()},
                              {{0, data.size(), serial + 1, Stage::visible, {}}}};
        allocations.emplace(base, std::move(allocation));
        allocated += data.size();
        ++intervals;
        ++serial;
    }
    void unmap(Address base) {
        if (sync.active()) throw Error{"sync_order", 0, base, 0, "resource"};
        const auto it = allocations.find(base);
        if (it == allocations.end()) throw Error{"missing_range", 0, base, 0, "resource"};
        allocated -= it->second.bytes.size();
        intervals -= it->second.intervals.size();
        allocations.erase(it);
    }

    ResourceView read(Address address, std::size_t size) { return snapshot(address, size, false); }
    ResourceView readback(Address address, std::size_t size) { return snapshot(address, size, true); }
    void replace(Address address, std::span<const uint8_t> bytes) {
        auto dst = edit(address, bytes.size(), {});
        std::ranges::copy(bytes, dst.begin());
    }

    WriteToken begin_write(Address address, std::size_t size) {
        const auto ticket = std::make_shared<const Ticket>(this, address, size);
        edit(address, size, ticket);
        return WriteToken(ticket);
    }
    void complete(const WriteToken& token, std::span<const uint8_t> bytes) {
        const auto ticket = token.ticket.lock();
        if (!ticket || ticket->owner != this)
            throw Error{"stale_resource_write", 0, 0, 0, "resource"};
        const auto address = ticket->address;
        const auto size = ticket->size;
        auto& a = locate(address, size)->second;
        auto it = std::ranges::find(a.intervals, ticket, &Interval::writer);
        if (it == a.intervals.end()) throw Error{"stale_resource_write", 0, address, size, "resource"};
        if (bytes.size() != size) throw Error{"resource_size", 0, address, size, "resource"};
        std::ranges::copy(bytes, a.bytes.begin() + it->begin);
        it->writer.reset();
        it->stage = Stage::completed;
    }

    void apply(const SyncEvent& event) {
        // Scratch label writes live in SyncState. A second backing store
        // for any of those four bytes would retain a stale value. Mapping
        // changes are forbidden until the matching acquire completes.
        if (event.kind == SyncOp::write_data) {
            for (const auto& [base, a] : allocations) {
                if (base <= event.address ? event.address - base < a.bytes.size()
                                          : base - event.address < sizeof(Word))
                    throw Error{"sync_label_alias", event.offset, event.address, sizeof(Word)};
            }
        }
        // The range acquire only covers the scratch label. Only the subsequent
        // global acquire publishes released resource bytes within its range.
        if (event.kind == SyncOp::acquire_global) {
            for (const auto& [base, a] : allocations)
                for (const auto& part : a.intervals)
                    if (part.stage == Stage::released &&
                        (base + part.begin < event.address || base + (part.end - 1) - event.address >= event.bytes))
                        throw Error{"sync_acquire_range", event.offset, base + part.begin, part.end - part.begin};
        }
        sync.apply(event, !pending());
        if (event.kind != SyncOp::release_mem && event.kind != SyncOp::acquire_global) return;
        const bool release = event.kind == SyncOp::release_mem;
        for (auto& [base, a] : allocations)
            for (auto& part : a.intervals)
                if (part.stage == (release ? Stage::completed : Stage::released))
                    part.stage = release ? Stage::released : Stage::visible;
    }
    void finish() const {
        sync.finish();
        if (pending()) throw Error{"pending_resource", 0, 0, 0, "resource"};
    }
};
}
