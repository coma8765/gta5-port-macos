#pragma once
#include "gpu/buffer_view.hpp"
#include "gpu/submission.hpp"

namespace ps5::gpu {
struct CompletionLabel {
    std::size_t bytes;
    Address value;
};

// Inspection can describe more release forms than a renderer can publish.
// Only validated DCB scratch writes and immediate, non-interrupting releases
// can be reproduced from a capture without a clock or an interrupt sink.
inline std::optional<CompletionLabel> completion_label(const SyncEvent& event, const WordBuffer& commands) {
    CompletionLabel label{event.bytes, event.value};
    switch (event.kind) {
    case SyncOp::standalone_release: {
        const auto select = event.mask >> 29;
        if (((event.mask >> 24) & 7) || select > 2)
            throw Error{"unsupported_completion_release_payload", event.offset, event.address, 0, "packet"};
        if (!select || !event.address) return {};
        label = {select * sizeof(Word), event.standalone_value};
        break;
    }
    case SyncOp::write_data:
    case SyncOp::release_mem: {
        const auto size = commands.words.size() * sizeof(Word);
        if (label.bytes != sizeof(Word) || size < label.bytes || event.address < commands.address ||
            event.address - commands.address > size - label.bytes)
            throw Error{"completion_label_outside_dcb_scratch", event.offset, event.address, label.bytes, "packet"};
        break;
    }
    case SyncOp::event_write: case SyncOp::nop: case SyncOp::wait_begin:
    case SyncOp::wait_reg_mem: case SyncOp::wait_end: case SyncOp::acquire_range:
    case SyncOp::acquire_global: case SyncOp::standalone_acquire:
        return {};
    default:
        throw Error{"unsupported_completion_effect", event.offset, event.address, 0, "packet"};
    }
    if (!event.address || event.address % label.bytes)
        throw Error{"unsupported_completion_label", event.offset, event.address, label.bytes, "packet"};
    check_resource_range(event.address, label.bytes);
    return label;
}
}
