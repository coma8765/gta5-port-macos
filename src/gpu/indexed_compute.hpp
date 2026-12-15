#pragma once
#include "gpu/shader/rdna.hpp"
#include "gpu/sync.hpp"
#include <cstring>

namespace ps5::gpu {
// One dispatch, optionally bracketed by complete AGC synchronization groups.
// The runtime only decodes their structure. A replay executor must apply them.
struct IndexedDispatch {
    CommandEvent command;
    std::vector<SyncEvent> before, after;

    std::array<Word, 4> descriptor(Word first) const {
        std::array<Word, 4> words;
        for (Word i = 0; i < words.size(); ++i) words[i] = command.require(first + i);
        return words;
    }

    // The guest's local X ID in v0 is also the global index for one group.
    Word lanes() const {
        const auto x = command.require(0x2e07);
        if (!x || x > 1024 || command.require(0x2e08) != 1 || command.require(0x2e09) != 1 ||
            command.count != (command.thread_dimensions ? x : 1))
            throw Error{"single_workgroup", command.offset};
        if (command.require(0x2e12) != 0 || command.require(0x2e13) != 16)
            throw Error{"unsupported_compute_layout", command.offset};
        return x;
    }

    Address entry() const {
        const Address low = command.require(0x2e0c);
        const Address high = command.require(0x2e0d);
        if (high > 0xff) throw Error{"invalid_compute_entry", command.offset};
        return (low << 8) | (high << 40);
    }

    std::vector<Word> program(std::span<const uint8_t> bytes) const {
        const auto address = entry();
        if (bytes.empty()) throw Error{"missing_range", command.offset, address, sizeof(Word)};
        if (bytes.size() % sizeof(Word) || bytes.size() / sizeof(Word) > max_rdna_words ||
            bytes.size() > (Address{1} << 48) - address)
            throw Error{"invalid_compute_entry", command.offset, address, bytes.size()};
        std::vector<Word> code(bytes.size() / sizeof(Word));
        std::memcpy(code.data(), bytes.data(), bytes.size());
        const auto decoded = decode_rdna(code);
        for (const auto& op : decoded.instructions()) {
            // RSRC1=0 in this wave64 layout allocates only v0 through v3.
            if (op.reg >= 4 || op.lhs >= 4 || op.rhs >= 4)
                throw Error{"unsupported_compute_layout", op.offset, address, bytes.size(), "compute"};
        }
        return code;
    }
};

inline IndexedDispatch indexed_dispatch(Submission input, Address commands) {
    CommandReducer reducer([](Word reg) {
        return (reg >= 0x2e07 && reg <= 0x2e09) || (reg >= 0x2e0c && reg <= 0x2e0d) ||
               (reg >= 0x2e12 && reg <= 0x2e13) || (reg >= 0x2e40 && reg <= 0x2e47);
    });
    IndexedDispatch result{};
    std::size_t end = 0;
    for (const auto& event : reducer.reduce_ordered(input, commands)) {
        if (const auto* cmd = std::get_if<CommandEvent>(&event)) {
            if (end || cmd->kind != CommandKind::dispatch) throw Error{"workload_order", cmd->offset};
            result.command = *cmd;
            end = cmd->offset + 5;
        } else {
            const auto& sync = std::get<SyncEvent>(event);
            if (!end) {
                result.before.push_back(sync);
                continue;
            }
            // No setup for another dispatch may trail the supported workload.
            if (sync.kind == SyncOp::event_write && sync.value == 0x410 && sync.offset != end)
                throw Error{"workload_order", end};
            result.after.push_back(sync);
            if (sync.kind == SyncOp::acquire_global) end = sync.offset + 8;
        }
    }
    if (!end || end != input.words.size()) throw Error{"workload_order", end ? end : input.words.size()};
    return result;
}
}
