#pragma once
#include "gpu/commands.hpp"

namespace ps5::gpu {
// One self-contained AGC synchronization stream, in a serial executor.
// No reads or writes through guest pointers. The only mutable location is
// the scratch label inside the NOP, never an external allocation or fence.
class SyncState {
    enum class Phase {
        idle, second, optional_third, nop, write, release, begin, wait, end, range, global
    };
    Phase phase{Phase::idle};
    Address location{};
    std::optional<Word> data;
    bool surface{};
    std::size_t next{};

    // Reduction checks the whole sequence symbolically before committing
    // register state. Only the execution path can publish a label value.
    friend class CommandReducer;
    enum class Mode { validate, pending, completed };
    void advance(const SyncEvent& e, Mode mode) {
        auto require = [&](bool ok) {
            if (!ok) throw Error{"sync_order", e.offset, e.address, e.bytes};
        };
        auto completed = [&] {
            if (mode == Mode::pending) throw Error{"sync_incomplete", e.offset, e.address, e.bytes};
        };
        auto label_op = [&](SyncOp op) {
            require(e.kind == op);
            if (e.address != location || e.bytes != 4)
                throw Error{"sync_label", e.offset, e.address, e.bytes};
        };
        if (active()) require(e.offset == next);
        switch (phase) {
        case Phase::idle:
            require(e.kind == SyncOp::event_write && e.value == 0x410);
            completed(); // Conservatively drain earlier work before cache events.
            phase = Phase::second;
            next = e.offset + 2;
            break;
        case Phase::second:
            require(e.kind == SyncOp::event_write && e.value == 46);
            completed();
            phase = Phase::optional_third;
            next += 2;
            break;
        case Phase::optional_third:
            if (e.kind == SyncOp::event_write) {
                require(e.value == 44);
                completed();
                phase = Phase::nop;
                next += 2;
                break;
            }
            [[fallthrough]];
        case Phase::nop:
            require(e.kind == SyncOp::nop && e.bytes == 32 && !(e.address & 7));
            surface = phase == Phase::optional_third;
            location = e.address;
            data.reset();
            phase = Phase::write;
            next += 10;
            break;
        case Phase::write:
            label_op(SyncOp::write_data);
            require(!e.value);
            if (mode != Mode::validate) data = e.value;
            phase = Phase::release;
            next += 5;
            break;
        case Phase::release:
            label_op(SyncOp::release_mem);
            require(e.value == 1 && e.action == (surface ? 0x52d : 0x514));
            completed();
            if (mode == Mode::completed) data = e.value;
            phase = Phase::begin;
            next += 8;
            break;
        case Phase::begin:
            label_op(SyncOp::wait_begin);
            phase = Phase::wait;
            next += 4;
            break;
        case Phase::wait:
            label_op(SyncOp::wait_reg_mem);
            require(e.mask == UINT32_MAX);
            if (mode != Mode::validate && (!data || (*data & e.mask) != e.value))
                throw Error{"sync_wait_failed", e.offset, location, 4};
            phase = Phase::end;
            next += 7;
            break;
        case Phase::end:
            require(e.kind == SyncOp::wait_end);
            phase = Phase::range;
            next += 3;
            break;
        case Phase::range: {
            // ACQUIRE_MEM covers all 256-byte blocks touched by the label.
            const auto start = location & ~Address{255};
            const auto blocks = (location - start + 32 + 255) / 256;
            require(e.kind == SyncOp::acquire_range && e.mask == 0x9000);
            if (e.address != start || e.bytes != blocks * 256)
                throw Error{"sync_acquire_range", e.offset, e.address, e.bytes};
            completed();
            phase = Phase::global;
            next += 8;
            break;
        }
        case Phase::global:
            require(e.kind == SyncOp::acquire_global && e.mask == (surface ? 0x320 : 0xc3a1));
            completed();
            phase = Phase::idle;
            break;
        }
    }
public:
    bool active() const { return phase != Phase::idle; }
    Address label() const { return location; }
    std::optional<Word> value() const { return data; }

    // Supply true only after every earlier operation completed successfully.
    // A failed check leaves the rejected event unconsumed.
    void apply(const SyncEvent& e, bool prior_completed) {
        advance(e, prior_completed ? Mode::completed : Mode::pending);
    }
    void finish() const {
        if (active()) throw Error{"incomplete_sync", next};
    }
};
}
