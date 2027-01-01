#pragma once

#include "scoped_child_draw.hpp"
#include "scoped_compute.hpp"
#include "scoped_context.hpp"
#include "scoped_delayed_grid.hpp"
#include "scoped_graphics_plan.hpp"
#include "scoped_graphics_sync.hpp"
#include "scoped_indirect.hpp"
#include "scoped_indexed_child.hpp"
#include "scoped_scissors.hpp"
#include "scoped_resources.hpp"
#include "gpu/buffer_view.hpp"
#include "gpu/submission.hpp"
#include <array>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string_view>

namespace ps5::runtime::live_profile {
// One snapshot per graphics queue. Default construction (including a legacy
// checkpoint with only SH user data) gives no evidence about CX.
class IndexedRasterQueue {
    using Bank = std::map<uint32_t, uint32_t>;
    Bank cx;
    uint32_t serial{};

public:
    // Raster subset of AnyPS5 7251c7a8, Execution/include/QueueState.hpp,
    // BuildInitialContextRegisters. AGC register-list defaults are distinct.
    static IndexedRasterQueue initial() {
        IndexedRasterQueue state;
        state.cx = {
            {0,0}, {0xc,0}, {0xd,0x40004000}, {0x83,0xffff}, {0x8c,0xaa99aaaa}, {0x8d,0},
            {0x94,0x80000000}, {0x95,0x40004000}, {0xb4,0}, {0xb5,0},
            {0x10f,0x3f800000}, {0x110,0}, {0x111,0x3f800000}, {0x112,0}, {0x113,0x3f800000}, {0x114,0},
            {0x1e0,0x20010001}, {0x200,0}, {0x201,0}, {0x202,0xcc0010}, {0x203,0},
            {0x204,0}, {0x205,0}, {0x206,0x43f}, {0x207,0}, {0x292,2}, {0x2d5,0},
            {0x2f8,0}, {0x2f9,0x2d}, {0x30e,UINT32_MAX}, {0x30f,UINT32_MAX}
        };
        state.cx.insert(initial_scissors.begin(),initial_scissors.end());
        return state;
    }

    // indexed-raster-v1 stores only values in ascending CX register order.
    // No register addresses or variable-size containers come from the file.
    // An unknown history stays unknown until a verified suspend.
    void checkpoint(auto& ar, uint32_t graphics_serial) {
        auto next = initial();
        std::array<uint32_t,31+initial_scissors.size()> values{};
        bool known = !cx.empty();
        uint32_t saved = known ? serial : graphics_serial;
        auto require = [](bool ok) {
            if (!ok) throw std::runtime_error("invalid_indexed_raster_checkpoint");
        };
        require(next.cx.size()==values.size());
        if (!ar.loading() && known) {
            require(cx.size()==values.size());
            size_t i = 0;
            for (const auto& [reg,value] : cx) {
                require(next.cx.contains(reg));
                values[i++] = value;
            }
        }
        ar(known,saved,values);
        require(saved==graphics_serial);
        if (known) {
            size_t i = 0;
            for (auto& entry : next.cx) {
                require(saved || values[i]==entry.second);
                entry.second = values[i++];
            }
            next.serial = saved;
        } else {
            for (auto value : values) require(!value);
            next = {};
        }
        if (ar.loading()) *this = std::move(next);
    }

    // Only values for the fixed register bank are transferable. Unknown
    // history must stay unknown until the next verified reset.
    template<class A> void checkpoint(A& ar, uint32_t sequence, uint32_t suspended) {
        bool known = !cx.empty();
        ar(known);
        if (!known) {
            if (ar.loading()) *this = {};
            return;
        }
        const auto defaults = initial();
        if (ar.loading()) cx = defaults.cx;
        ar(serial);
        if (serial != sequence || cx.size() != defaults.cx.size())
            throw std::runtime_error("checkpoint_raster_sequence");
        for (auto& [reg, value] : cx) {
            if (!defaults.cx.contains(reg)) throw std::runtime_error("checkpoint_raster_register");
            ar(value);
        }
        if (serial == suspended && cx != defaults.cx)
            throw std::runtime_error("checkpoint_raster_reset");
    }

    // Only the queue owner, after a successful scoped_suspend_point. A gap
    // in captures or an empty restore packet does not establish a suspend.
    static IndexedRasterQueue after_suspend(uint32_t suspended_serial) {
        if (!suspended_serial) throw gpu::Error{"invalid_indexed_raster_suspend",0};
        auto state = initial();
        state.serial = suspended_serial;
        return state;
    }

    const Bank& inherited(const gpu::SubmissionCapture& capture) const & {
        if (cx.empty() || capture.origin != gpu::Origin::live || capture.queue_id != 1 ||
            !capture.sequence || capture.sequence - 1 != serial)
            throw gpu::Error{"unverified_indexed_raster_queue",0};
        return cx;
    }
    const Bank& inherited(const gpu::SubmissionCapture&) const && = delete;

    // Work::initial only. Use the same paused capture and empty journal as
    // stage_scoped_graphics. Install the result only after that executor and
    // journal.commit() succeed. The proof covers one taken call and any
    // skipped calls. Independent indexed draws use their own proof below.
    [[nodiscard]] IndexedRasterQueue pending_initial(const gpu::SubmissionCapture& capture,
                                                     ScopedWriteSet& journal) const {
        inherited(capture);
        gpu::validate_submission(capture);
        const auto words = std::span(capture.commands.words);
        gpu::check_resource_range(capture.commands.address,words.size_bytes());
        auto next = *this;
        next.serial = capture.sequence;
        size_t at = 0;
        auto require = [&](bool ok) {
            if (!ok) throw gpu::Error{"unsupported_indexed_raster_history",at};
        };
        require(!journal.size());
        // Charge each use, even when the same captured table is read twice.
        // Register each dependency for comparison at commit only once.
        enum class Kind { predicate, child, table };
        struct Input { Kind role; gpu::WordBuffer buffer; };
        std::map<uint64_t,Input> inputs;
        size_t remaining = gpu::max_submission_words;
        auto read = [&](uint64_t address, size_t count, Kind kind, bool shader = false)
                -> std::span<const uint32_t> {
            require(address && !(address % 4) && count && count <= remaining);
            remaining -= count;
            gpu::check_resource_range(address,count*4);
            const auto bytes = shader ? scoped_chain_table(capture,address,count*4)
                                      : scoped_input(capture,address,count*4);
            const auto [it,added] = inputs.try_emplace(address);
            auto& [role,buffer] = it->second;
            if (added) {
                require(inputs.size() <= gpu::max_submission_resources);
                role = kind;
                buffer.address = address;
                buffer.words.resize(count);
                std::memcpy(buffer.words.data(),bytes.data(),bytes.size());
            }
            require(role == kind && buffer.words.size() == count);
            return buffer.words;
        };
        auto table = [&](std::span<const uint32_t> p, bool shader) {
            require(p.size() >= 5 && p[3] == 0x80000000 && p[4] && p[4] <= 0x3fff);
            return read(p[1] | (uint64_t(p[2]) << 32),2*p[4],Kind::table,shader);
        };
        // Reconstruct the fresh graphics executor's input in issue order.
        // A child may inherit a live pixel program or a topology.
        ScopedChildState state;
        bool taken = false;
        try {
            for (const auto& unit : plan_scoped_graphics(words,capture.commands.address)) {
                at = unit.offset;
                const auto p = words.subspan(at,unit.length);
                if (unit.kind == ScopedGraphicsUnit::registers) {
                    if ((p[0] & 0xffff) == 0x7600) {
                        require(p[1] >= 0x240 && p[1] < 0x250 && p.size()-2 <= 0x250-p[1]);
                        for (size_t j = 2; j < p.size(); ++j) state.shader[p[1]+j-2] = p[j];
                        continue;
                    }
                    const auto pairs = table(p,p[0] == 0xc0036300);
                    auto& bank = p[0] == 0xc0036300 ? state.shader : state.user_config;
                    for (size_t j = 0; j < pairs.size(); j += 2) {
                        const auto reg = pairs[j];
                        require(reg < 0x400);
                        if (p[0] != 0xc0039f00) bank[reg] = pairs[j+1];
                        else if (auto it = next.cx.find(reg); it != next.cx.end()) it->second = pairs[j+1];
                    }
                } else if (unit.kind == ScopedGraphicsUnit::conditional) {
                    const auto jump = scoped_predicated_jump(p);
                    const auto predicate = read(jump.predicate,2,Kind::predicate);
                    if (!predicate[0] && !predicate[1]) continue;
                    require(!taken);
                    taken = true;
                    const auto body = read(jump.child,jump.count,Kind::child);
                    validate_scoped_jump_child(body);
                    require(body.front() == 0xc0031068);
                    // Preflight proved packet boundaries. Pin indirect inputs
                    // before expanding them, including repeated table uses.
                    for (auto q = body; !q.empty();) {
                        const auto h = q.front();
                        if (h == 0xc0039f00 || h == 0xc0036300 || h == 0xc0036400)
                            (void)table(q,false);
                        q = q.subspan(h >> 30 == 2 || h == 0xffff1000 ? 1 : 2 + ((h >> 16) & 0x3fff));
                    }
                    // ApplyContextState 3 saves and clears CX only. The shared
                    // validator confines every CX write to that scope, checks
                    // each draw and requires a matching operation 2 on return.
                    // SH, UC and instances survive the pop.
                    state = scoped_noop_child(capture,jump,state);
                }
            }
        } catch (const std::runtime_error&) {
            throw gpu::Error{"unsupported_indexed_raster_history",at};
        }
        // Only install pins after the entire proof succeeds. Journal errors
        // are terminal for this transaction, including a failed pin.
        for (const auto& [address,input] : inputs) journal.protect_parent(input.buffer);
        return next;
    }

    // Derive the successor from the complete, immutable parent stream,
    // including restores after the last draw. Stage alongside the ordinary
    // executor and install only after it validates and commits the journal.
    // Neither the resource observer nor the last draw proves terminal CX.
    [[nodiscard]] IndexedRasterQueue pending(const gpu::SubmissionCapture& capture) const {
        inherited(capture);
        gpu::validate_submission(capture);
        std::vector<gpu::Snapshot> memory;
        for (const auto& r : capture.resources) memory.push_back({r.address,r.bytes});
        return successor(capture,memory,nullptr);
    }

    // Use the same immutable owner as mixed draw reduction and its journal.
    // Overflow can contain any register list, the final restore or predicate.
    // Only the queue owner may publish the returned state after commit.
    [[nodiscard]] IndexedRasterQueue pending(const IndexedLiveInventory& inventory) const {
        inherited(inventory.diagnostic());
        return successor(inventory.diagnostic(),inventory.memory(),&inventory);
    }

private:
    IndexedRasterQueue successor(const gpu::SubmissionCapture& capture,
            std::span<const gpu::Snapshot> memory, const IndexedLiveInventory* inventory) const {
        const auto words = std::span(capture.commands.words);
        if (!capture.commands.address) throw gpu::Error{"invalid_command_range",0};
        gpu::check_resource_range(capture.commands.address,words.size_bytes());
        const auto start = empty_context_prefix(words);
        std::vector<gpu::Packet> packets;
        try {
            packets = gpu::inspect({words.subspan(start),memory}, gpu::RegisterTables::defer_empty_sh);
        } catch (gpu::Error& e) {
            if (e.stage && std::string_view(e.stage) == "packet") e.offset += start;
            throw;
        }
        auto next = *this;
        next.serial = capture.sequence;
        bool indexed = false, taken = false;
        scoped_detail::IndexedRestores restores;
        for (size_t i = 0; i < packets.size(); ++i) {
            const auto& p = packets[i];
            const auto at = start + p.offset;
            const auto header = words[at];
            if (header == 0xc0033500 || header == 0xc0042700) indexed = true;
            auto require = [&](bool ok) {
                if (!ok) throw gpu::Error{"unsupported_indexed_raster_history",at};
            };
            const bool restoring = restores.contains(at,words.subspan(at));
            if (header == 0xc0036300 && p.pairs.empty()) {
                require(restoring && scoped_detail::empty_sh_restore(words.subspan(at)));
                continue;
            }
            auto write = [&](uint32_t reg, uint32_t value) {
                require(reg < 0x400);
                // Only the tracked CX subset can be inherited. Attachments,
                // export masks, shader data and topology remain pass-local.
                if (auto it = next.cx.find(reg); it != next.cx.end()) it->second = value;
            };
            if (header == 0xc0039f00 || (inventory && (header == 0xc0036300 || header == 0xc0036400))) {
                // inspect bounds expansion but accepts adjacent snapshots.
                // Require the exact observed operand before consuming pairs.
                require(p.address != 0);
                if (inventory) {
                    try { (void)inventory->table(p.address,p.pairs.size()/2); }
                    catch (gpu::Error& e) { e.offset = at; throw; }
                } else (void)gpu::resource_range(p.address,p.pairs.size()*4,memory);
                for (size_t j = 0; j < p.pairs.size(); j += 2) {
                    if (header == 0xc0039f00) write(p.pairs[j],p.pairs[j+1]);
                    else require(p.pairs[j] < 0x400); // SH and UC stay in the draw reducer.
                }
            } else if ((header & 0xc000ffff) == 0xc0006900) {
                const auto w = p.payload;
                require(w.size() >= 2 && w[0] < 0x400 && w.size()-1 <= 0x400-w[0]);
                for (uint32_t j = 1; j < w.size(); ++j) write(w[0]+j-1,w[j]);
            } else if (header == 0xc0022000 || header == 0xc0081000) {
                const auto tail = words.subspan(at);
                const size_t count = header == 0xc0022000 ? 12 : scoped_graphics_sync_words(tail);
                require(count <= tail.size());
                try {
                    if (header == 0xc0022000) {
                        // A taken child must return the entire CX bank unchanged.
                        const auto jump = scoped_predicated_jump(tail.first(count));
                        if (inventory) {
                            require(inventory->operands().contains({jump.predicate,8,IndexedOperand::Source::mapping}));
                            const auto it = std::ranges::find(memory,jump.predicate,&gpu::Snapshot::address);
                            require(it != memory.end() && it->data.size() == 8);
                        }
                        const auto predicate = gpu::resource_range(jump.predicate,8,memory);
                        if (std::ranges::any_of(predicate,[](auto byte) { return byte != 0; })) {
                            require(indexed && !taken);
                            (void)scoped_detail::indexed_child(capture,jump,inventory);
                            taken = true;
                        }
                    } else {
                        // Validate the whole scratch barrier as one unit.
                        const auto base = inventory && inventory->chain() ? inventory->chain()->address(at,count) :
                                          capture.commands.address+4*at;
                        (void)decode_scoped_graphics_sync(tail.first(count),base);
                    }
                } catch (const std::runtime_error&) {
                    throw gpu::Error{"unsupported_indexed_raster_history",at};
                }
                while (i+1 < packets.size() && packets[i+1].offset < p.offset+count) ++i;
            } else if ((header & 0xc000ffff) != 0xc0007600) {
                switch (header) {
                case 0xc0036300: case 0xc0036400: case 0xc0017900: case 0xc0017a00:
                case 0xc0002f00: case 0xc0012600: case 0xc0001300: case 0xc0031500:
                case 0xc0033500: case 0xc0042700: case 0xc0021018: case 0xc004105c:
                case 0xc0064900: case 0xc0004600: case 0xc0065800:
                    break;
                default: require(false); // Includes unresolved chains and context stack operations.
                }
            }
        }
        return next;
    }
};
}
