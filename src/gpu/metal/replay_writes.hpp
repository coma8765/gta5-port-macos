#pragma once

#include "gpu/commands.hpp"

namespace ps5::gpu::metal {

// A synchronization operation may also write memory. A write not modeled
// by the renderer invalidates its last known contents until a full overwrite.
class ReplayWrites {
    struct Write {
        Address address;
        size_t bytes, offset;
        bool unknown, standalone;
    };
    std::vector<Write> writes;

public:
    void observe(const SyncEvent& event) {
        size_t bytes = 0;
        bool unknown = false;
        if (event.kind == SyncOp::write_data || event.kind == SyncOp::release_mem) {
            bytes = event.bytes;
            unknown = !bytes;
        } else if (event.kind == SyncOp::standalone_release && event.address) {
            // DATA_SEL 0 writes nothing. Selections 1–4 use the inline
            // dword or qword path in AnyPS5's Pm4.cpp. Other payloads
            // have no supported, independently modeled footprint.
            const auto select = event.mask >> 29;
            if (select == 1) bytes = 4;
            else if (select >= 2 && select <= 4) bytes = 8;
            else unknown = select != 0;
        }
        const bool standalone = event.kind == SyncOp::standalone_release;
        if (bytes && bytes - 1 > UINT64_MAX - event.address) unknown = true;
        constexpr Address address_limit = Address{1} << 48;
        if (standalone && bytes &&
            (event.address % bytes || event.address >= address_limit || bytes > address_limit - event.address))
            unknown = true;
        if (bytes || unknown) writes.push_back({event.address, bytes, event.offset, unknown, standalone});
    }

    void require_unchanged(Address address, size_t bytes, size_t before,
                           std::optional<size_t> producer = std::nullopt,
                           bool only_standalone = false) const {
        // Sync events arrive in packet order. Producers and checked input
        // boundaries exclude all writes through their packet offset.
        const auto first = producer ? std::ranges::upper_bound(writes, *producer, {}, &Write::offset)
                                    : writes.begin();
        for (auto it = first; it != writes.end() && it->offset < before; ++it) {
            const auto& write = *it;
            if (only_standalone && !write.standalone) continue;
            const auto overlaps = address <= write.address ? write.address - address < bytes :
                                                             address - write.address < write.bytes;
            if (write.unknown || overlaps)
                throw Error{write.unknown ? "unsupported_replay_memory_write" : "replay_memory_write_alias",
                            write.offset, address, bytes, "resource"};
        }
    }
    void require_immutable_inputs(Address commands, size_t command_bytes,
                                  std::span<const Snapshot> snapshots, size_t before,
                                  std::optional<size_t> previously_checked = std::nullopt) const {
        // Scratch-sequence writes to the command buffer are already
        // validated by reduction. Standalone writes have no such proof.
        const auto first = previously_checked ? std::ranges::upper_bound(writes, *previously_checked, {}, &Write::offset)
                                              : writes.begin();
        auto it = first;
        while (it != writes.end() && it->offset < before && !it->standalone) ++it;
        if (it == writes.end() || it->offset >= before) return;
        require_unchanged(commands, command_bytes, before, previously_checked, true);
        for (const auto& input : snapshots)
            require_unchanged(input.address, input.data.size(), before, previously_checked, true);
    }
};

}
