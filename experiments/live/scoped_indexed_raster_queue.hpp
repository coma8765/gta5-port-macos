#pragma once

#include "scoped_context.hpp"
#include "scoped_graphics_sync.hpp"
#include "scoped_indirect.hpp"
#include "scoped_scissors.hpp"
#include "gpu/buffer_view.hpp"
#include "gpu/submission.hpp"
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

    // Derive the successor from the complete, immutable parent stream,
    // including restores after the last draw. Stage alongside the ordinary
    // executor and install only after it validates and commits the journal.
    // Neither the resource observer nor the last draw proves terminal CX.
    [[nodiscard]] IndexedRasterQueue pending(const gpu::SubmissionCapture& capture) const {
        inherited(capture);
        gpu::validate_submission(capture);
        std::vector<gpu::Snapshot> memory;
        for (const auto& r : capture.resources) memory.push_back({r.address,r.bytes});
        const auto words = std::span(capture.commands.words);
        if (!capture.commands.address) throw gpu::Error{"invalid_command_range",0};
        gpu::check_resource_range(capture.commands.address,words.size_bytes());
        const auto start = empty_context_prefix(words);
        std::vector<gpu::Packet> packets;
        try {
            packets = gpu::inspect({words.subspan(start),memory});
        } catch (gpu::Error& e) {
            if (e.stage && std::string_view(e.stage) == "packet") e.offset += start;
            throw;
        }
        auto next = *this;
        next.serial = capture.sequence;
        for (size_t i = 0; i < packets.size(); ++i) {
            const auto& p = packets[i];
            const auto at = start + p.offset;
            const auto header = words[at];
            auto require = [&](bool ok) {
                if (!ok) throw gpu::Error{"unsupported_indexed_raster_history",at};
            };
            auto write = [&](uint32_t reg, uint32_t value) {
                require(reg < 0x400);
                // Only the tracked CX subset can be inherited. Attachments,
                // export masks, shader data and topology remain pass-local.
                if (auto it = next.cx.find(reg); it != next.cx.end()) it->second = value;
            };
            if (header == 0xc0039f00) {
                // inspect bounds repeated expansion. Also require one
                // unambiguous 48-bit allocation for the full pair table.
                require(p.address != 0);
                (void)gpu::resource_range(p.address,p.pairs.size()*4,memory);
                for (size_t j = 0; j < p.pairs.size(); j += 2)
                    write(p.pairs[j],p.pairs[j+1]);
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
                        // Only skip a child with an immutable false predicate.
                        const auto jump = scoped_predicated_jump(tail.first(count));
                        const auto predicate = gpu::resource_range(jump.predicate,8,memory);
                        require(std::ranges::all_of(predicate,[](auto byte) { return !byte; }));
                    } else {
                        // Validate the whole scratch barrier as one unit.
                        (void)decode_scoped_graphics_sync(tail.first(count),capture.commands.address+4*at);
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
