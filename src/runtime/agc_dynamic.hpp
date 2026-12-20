#pragma once

#include "runtime/agc_indirect.hpp"
#include "runtime/agc_acquire.hpp"
#include "runtime/agc_patch.hpp"
#include "runtime/agc_scratch.hpp"
#include "runtime/agc_draw_auto.hpp"
#include "runtime/agc_direct.hpp"
#include "runtime/agc_event.hpp"
#include "runtime/agc_compute.hpp"
#include "runtime/agc_acquire.hpp"
#include "runtime/agc_payload.hpp"
#include "runtime/agc_queue.hpp"
#include "gpu/submission.hpp"
#include "services/memory.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <vector>

namespace ps5::runtime {

struct DynamicListSnapshot {
    uint32_t header{};
    uint64_t packet{}, dcb{}, table{}, capacity{};
    uint32_t count{}, pending{};
    bool drawn{};
};

struct DynamicDrawToken {
    uint64_t dcb{}, generation{}, bottom{}, top{}, up{}, draw_packet{}, draw_end{};
    uint32_t draw_count{};
};

struct DynamicCaptureBaseline {
    uint64_t dcb{}, generation{}, bottom{}, top{}, cursor{};
    std::vector<uint32_t> words;
};

// ABI-level state for an AGC register list. This is deliberately independent
// of a caller frame or a profiled phase. The packet and the guest DCB remain
// authoritative; pending/drawn are emulator facts not represented in either.
struct DynamicAgcList {
    uint32_t header{};
    uint64_t packet{}, dcb{}, table{}, capacity{512};
    uint32_t count{};
    uint32_t pending{};
    bool drawn{};
};

class DynamicAgcState {
    std::vector<DynamicAgcList> lists_;
    uint64_t generation_{1};
    std::optional<DynamicDrawToken> last_draw_;
    std::optional<DynamicCaptureBaseline> baseline_;

    static uint64_t table_capacity(cpu::Engine& engine, uint64_t table) {
        if (!table || table % 8) return 0;
        constexpr uint64_t max_entries = 512;
        if (engine.gpu_readable(table, max_entries * 8)) return max_entries;

        // Whole-range readability is monotone for prefixes of this table.
        // Search between the empty prefix and the failed full-length probe.
        uint64_t readable = 0;
        uint64_t unreadable = max_entries;
        while (unreadable - readable > 1) {
            const auto entries = readable + (unreadable - readable) / 2;
            if (engine.gpu_readable(table, entries * 8)) readable = entries;
            else unreadable = entries;
        }
        return readable;
    }

    DynamicAgcList* find(uint64_t packet, uint32_t header) {
        auto it = std::ranges::find_if(lists_, [&](const auto& item) {
            return item.packet == packet && item.header == header;
        });
        return it == lists_.end() ? nullptr : &*it;
    }

    const DynamicAgcList* find(uint64_t packet, uint32_t header) const {
        auto it = std::ranges::find_if(lists_, [&](const auto& item) {
            return item.packet == packet && item.header == header;
        });
        return it == lists_.end() ? nullptr : &*it;
    }

public:
    static uint64_t payload(cpu::Engine& engine, const cpu::Registers& args) {
        std::array<uint8_t, 8> bytes{};
        if (!args.rsi || engine.memory().read(args.rsi, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("dynamic_agc_invalid_payload");
        const auto words = std::bit_cast<std::array<uint32_t, 2>>(bytes);
        switch (words[0]) {
        case 0xc0007600u | (12u << 16): return agc_payload<12>(engine, args, words[1]);
        case 0xc0007600u | (16u << 16): return agc_payload<16>(engine, args, 12);
        case 0xc0007600u | (20u << 16): return agc_payload<20>(engine, args, 12);
        case 0xc0007600u | (28u << 16): return agc_payload<28>(engine, args, 12);
        case 0xc0007600u | (30u << 16): return agc_payload<30>(engine, args, 12);
        default: throw std::runtime_error("dynamic_agc_unsupported_payload");
        }
    }

    DynamicAgcList& indirect(cpu::Engine& engine, const cpu::Registers& args, uint32_t header) {
        if (args.rdx > UINT32_MAX || (!args.rsi && args.rdx))
            throw std::runtime_error("dynamic_agc_invalid_indirect");
        std::array<uint8_t, 8> cursor{};
        if (!args.rdi || args.rdi > UINT64_MAX - 24 ||
            engine.memory().read(args.rdi + 16, cursor) != cpu::CopyResult::ok)
            throw std::runtime_error("dynamic_agc_invalid_dcb");
        if (auto* old = find(std::bit_cast<uint64_t>(cursor), header);
            old && (old->pending || old->drawn))
            throw std::runtime_error("dynamic_agc_list_busy");
        const auto capacity = args.rsi ? table_capacity(engine, args.rsi) : 512;
        if (args.rdx > capacity) throw std::runtime_error("dynamic_agc_invalid_count");
        const auto packet = header == indirect::cx ? agc_cx_indirect(engine, args) :
                            header == indirect::sh ? agc_sh_indirect(engine, args) :
                                                     agc_uc_indirect(engine, args);
        if (auto* old = find(packet, header)) {
            if (old->pending || old->drawn) throw std::runtime_error("dynamic_agc_list_busy");
            old->table = args.rsi;
            old->count = static_cast<uint32_t>(args.rdx);
            return *old;
        }
        lists_.push_back({header, packet, args.rdi, args.rsi, capacity,
                          static_cast<uint32_t>(args.rdx), 0, false});
        return lists_.back();
    }

    DynamicAgcList& address(cpu::Engine& engine, const cpu::Registers& args, uint32_t header) {
        auto* list = find(args.rdi, header);
        if (!list) throw std::runtime_error("dynamic_agc_unknown_packet");
        if (list->pending || list->drawn) throw std::runtime_error("dynamic_agc_list_busy");
        const auto words = indirect::checked_packet(engine, args.rdi, header);
        const auto capacity = table_capacity(engine, args.rsi);
        if (!args.rsi || args.rsi % 8 || words[4] > capacity)
            throw std::runtime_error("dynamic_agc_invalid_table");
        // Validate all guest ranges before the packet's pointer field is changed.
        switch (header) {
        case indirect::cx: agc_cx_address(engine, args); break;
        case indirect::sh: agc_sh_address(engine, args); break;
        case indirect::uc: agc_uc_address(engine, args); break;
        default: throw std::runtime_error("dynamic_agc_unknown_header");
        }
        list->table = args.rsi;
        list->count = words[4];
        list->capacity = capacity;
        return *list;
    }

    // Return false when this shared memcpy is ordinary libc; callers may then
    // execute the normal guest memcpy path. Return true only for a registered
    // AGC list whose source/destination/length match the live ABI call.
    bool copy(cpu::Engine& engine, const cpu::Registers& args) {
        DynamicAgcList* list = nullptr;
        DynamicAgcList* blocked = nullptr;
        for (auto& candidate : lists_) {
            if (!candidate.table || args.rdi != candidate.table + uint64_t(candidate.count) * 8) continue;
            if (!candidate.drawn && !candidate.pending) list = &candidate;
            else blocked = &candidate;
        }
        if (!list) {
            if (blocked) throw std::runtime_error("dynamic_agc_invalid_copy");
            return false;
        }
        const auto words = args.rdx / 8;
        if (!args.rdx || args.rdx % 8 || !args.rsi || args.rdx > 1024 * 1024 ||
            words > list->capacity - list->count || list->drawn || list->pending)
            throw std::runtime_error("dynamic_agc_invalid_copy");
        std::vector<uint8_t> source(args.rdx);
        if (engine.memory().read(args.rsi, source) != cpu::CopyResult::ok)
            throw std::runtime_error("dynamic_agc_invalid_copy_source");
        indirect::verify_list(engine, list->packet, list->header, list->table, list->count);
        services::guest_memcpy(engine.memory(), args.rdi, args.rsi, args.rdx);
        list->pending = static_cast<uint32_t>(words);
        return true;
    }

    DynamicAgcList& add(cpu::Engine& engine, const cpu::Registers& args, uint32_t header) {
        auto* list = find(args.rdi, header);
        if (!list) throw std::runtime_error("dynamic_agc_unknown_packet");
        if (!list->pending || args.rsi != list->pending)
            throw std::runtime_error("dynamic_agc_invalid_add");
        if (list->count > list->capacity - list->pending)
            throw std::runtime_error("dynamic_agc_invalid_add");
        indirect::verify_list(engine, list->packet, list->header, list->table, list->count);
        indirect::add(engine, args, header);
        list->count += list->pending;
        list->pending = 0;
        return *list;
    }

    void mark_drawn(uint64_t packet, uint32_t header) {
        auto* list = find(packet, header);
        if (!list || list->pending) throw std::runtime_error("dynamic_agc_invalid_draw");
        list->drawn = true;
    }

    const DynamicAgcList* lookup(uint64_t packet, uint32_t header) const {
        return find(packet, header);
    }

    uint64_t cursor(cpu::Engine& engine, uint64_t dcb) const {
        std::array<uint8_t, 8> bytes{};
        if (!dcb || engine.memory().read(dcb + 16, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("dynamic_agc_invalid_dcb_cursor");
        return std::bit_cast<uint64_t>(bytes);
    }

    void mark_drawn_dcb(uint64_t dcb) {
        bool found = false;
        for (auto& list : lists_) {
            if (list.dcb != dcb) continue;
            if (list.pending) throw std::runtime_error("dynamic_agc_invalid_draw");
            found = true;
        }
        if (!found) throw std::runtime_error("dynamic_agc_invalid_draw");
        for (auto& list : lists_)
            if (list.dcb == dcb) list.drawn = true;
    }

    void validate_draw_dcb(cpu::Engine& engine, uint64_t dcb) const {
        std::array<uint8_t, 56> bytes{};
        if (!dcb || engine.memory().read(dcb, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("dynamic_agc_invalid_draw_dcb");
        const auto words = std::bit_cast<std::array<uint64_t, 7>>(bytes);
        const auto down = words[3] ? words[3] : words[1];
        if (!words[0] || words[0] > words[2] || words[2] > down || down > words[1] ||
            ((words[0] | words[1] | words[2] | down) & 3))
            throw std::runtime_error("dynamic_agc_invalid_draw_dcb");
        const auto cursor = words[2];
        const auto overlaps = [](uint64_t left, uint64_t left_size, uint64_t right,
                                 uint64_t right_size) {
            return left_size && right_size && left <= UINT64_MAX - left_size &&
                   right <= UINT64_MAX - right_size && left < right + right_size &&
                   right < left + left_size;
        };
        bool found = false;
        for (const auto& list : lists_) {
            if (list.dcb != dcb) continue;
            if (list.pending || !list.packet || !list.table || list.count > list.capacity)
                throw std::runtime_error("dynamic_agc_invalid_draw");
            if (list.packet < words[0] || list.packet > UINT64_MAX - sizeof(indirect::Packet) ||
                list.packet + sizeof(indirect::Packet) > cursor)
                throw std::runtime_error("dynamic_agc_invalid_draw");
            indirect::verify_list(engine, list.packet, list.header, list.table, list.count);
            if (list.count && !engine.gpu_readable(list.table, uint64_t(list.count) * 8))
                throw std::runtime_error("dynamic_agc_invalid_draw");
            if (overlaps(cursor, 12, list.table, uint64_t(list.count) * 8))
                throw std::runtime_error("dynamic_agc_draw_table_overlap");
            found = true;
        }
        if (!found) throw std::runtime_error("dynamic_agc_invalid_draw");
    }

    uint64_t draw(cpu::Engine& engine, const cpu::Registers& args) {
        if (args.rsi > UINT32_MAX) throw std::runtime_error("dynamic_agc_invalid_draw_count");
        validate_draw_dcb(engine, args.rdi);
        return agc_draw_auto(engine, args, cursor(engine, args.rdi), args.rsi);
    }

    void commit_draw(uint64_t dcb) { mark_drawn_dcb(dcb); }

    void commit_draw(cpu::Engine& engine, uint64_t dcb, uint64_t packet, uint32_t count) {
        std::array<uint8_t, 32> bytes{};
        if (!dcb || engine.memory().read(dcb, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("dynamic_agc_invalid_draw_token");
        const auto words = std::bit_cast<std::array<uint64_t, 4>>(bytes);
        if (!words[0] || words[0] > words[2] || words[2] > words[3] || words[3] > words[1] ||
            !packet || packet < words[0] || packet > words[2] || packet % 4 ||
            packet > UINT64_MAX - 12 || packet + 12 > words[2])
            throw std::runtime_error("dynamic_agc_invalid_draw_token");
        std::array<uint8_t, 12> draw{};
        if (engine.memory().read(packet, draw) != cpu::CopyResult::ok ||
            std::bit_cast<std::array<uint32_t, 3>>(draw) != std::array<uint32_t, 3>{0xc0012d00, count, 2})
            throw std::runtime_error("dynamic_agc_invalid_draw_token");
        const auto draw_end = packet + sizeof(draw);
        mark_drawn_dcb(dcb);
        last_draw_ = DynamicDrawToken{dcb, generation_, words[0], words[1], words[2], packet, draw_end, count};
    }

    uint64_t generation() const { return generation_; }
    bool capture_active() const { return baseline_.has_value() && last_draw_.has_value(); }
    const std::optional<DynamicDrawToken>& last_draw() const { return last_draw_; }
    const std::optional<DynamicCaptureBaseline>& baseline() const { return baseline_; }
    std::vector<DynamicListSnapshot> snapshot_lists() const {
        std::vector<DynamicListSnapshot> result;
        result.reserve(lists_.size());
        for (const auto& list : lists_)
            result.push_back({list.header, list.packet, list.dcb, list.table, list.capacity,
                              list.count, list.pending, list.drawn});
        return result;
    }

    void reset(uint64_t dcb = 0) {
        if (!dcb) {
            lists_.clear();
            last_draw_.reset();
            baseline_.reset();
            ++generation_;
            return;
        }
        std::erase_if(lists_, [&](const auto& item) { return item.dcb == dcb; });
        const bool affected = (last_draw_ && last_draw_->dcb == dcb) ||
                              (baseline_ && baseline_->dcb == dcb);
        if (last_draw_ && last_draw_->dcb == dcb) last_draw_.reset();
        if (baseline_ && baseline_->dcb == dcb) baseline_.reset();
        if (affected) ++generation_;
    }

    void activate_capture(cpu::Engine& engine, uint64_t dcb) {
        std::array<uint8_t, 32> bytes{};
        if (!dcb || engine.memory().read(dcb, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("dynamic_agc_invalid_capture_baseline");
        const auto words = std::bit_cast<std::array<uint64_t, 4>>(bytes);
        if (!words[0] || words[0] > words[2] || words[2] > words[3] || words[3] > words[1] ||
            (words[2] - words[0]) % 4 || words[2] - words[0] > gpu::max_submission_bytes ||
            (words[2] - words[0]) / 4 > gpu::max_submission_words ||
            !engine.gpu_readable(words[0], words[2] - words[0]))
            throw std::runtime_error("dynamic_agc_invalid_capture_baseline");
        const auto count = (words[2] - words[0]) / 4;
        DynamicCaptureBaseline baseline{dcb, generation_, words[0], words[1], words[2],
                                        std::vector<uint32_t>(count)};
        if (count && engine.memory().read(words[0],
                {reinterpret_cast<uint8_t*>(baseline.words.data()), count * sizeof(uint32_t)}) != cpu::CopyResult::ok)
            throw std::runtime_error("dynamic_agc_invalid_capture_baseline");
        baseline_ = std::move(baseline);
    }

    DynamicAgcList& adopt(uint32_t header, uint64_t packet, uint64_t dcb, uint64_t table,
                          uint32_t count, uint64_t capacity) {
        if (!packet || !dcb || !table || !capacity || count > capacity)
            throw std::invalid_argument("dynamic_agc_invalid_adoption");
        if (find(packet, header)) throw std::invalid_argument("dynamic_agc_duplicate_adoption");
        lists_.push_back({header, packet, dcb, table, capacity, count, 0, true});
        return lists_.back();
    }
};

// Generic live scratch synchronization.  The descriptor and callback are
// guest-provided; no profiled caller frame or command-buffer base is used.
class DynamicScratchState {
    uint64_t descriptor_{}, callback_{}, dcb_{}, relocated_{}, acquire_label_{};
    bool active_{}, ready_{}, released_{}, patch_pending_{}, surface_{};
    PatchOp next_patch_{PatchOp::payload};
    AcquireBuffer acquire_buffer_;

    void validate_dcb(cpu::Engine& engine, uint64_t dcb, uint64_t cursor) const {
        std::array<uint8_t, 56> bytes{};
        if (!dcb || dcb % 8 || engine.memory().read(dcb, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_dynamic_scratch_dcb");
        const auto words = std::bit_cast<std::array<uint64_t, 7>>(bytes);
        const auto down = words[3] ? words[3] : words[1];
        const auto reserved = uint32_t(words[6]);
        if (!words[0] || words[0] > words[2] || words[2] > down || down > words[1] ||
            ((words[0] | words[1] | words[2] | down) & 3) || cursor != words[2] ||
            down - cursor < uint64_t(reserved) * 4 + sizeof(scratch_words) ||
            !engine.gpu_readable(cursor, sizeof(scratch_words)))
            throw std::runtime_error("invalid_dynamic_scratch_dcb");
    }

    uint64_t callback(cpu::Engine& engine, uint64_t descriptor) {
        std::array<uint8_t, 8> bytes{};
        if (engine.memory().read(descriptor + 32, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_dynamic_scratch_callback");
        return std::bit_cast<uint64_t>(bytes);
    }

public:
    bool active() const { return active_; }
    bool ready() const { return ready_; }
    bool expects_patch() const { return patch_pending_; }
    void reset() { *this = {}; }

    uint64_t scratch(cpu::Engine& engine, const cpu::Registers& args, ScratchOp op, bool surface = false) {
        if (op == ScratchOp::release && !active_)
            return agc_release_standalone(engine, args);
        if (op == ScratchOp::nop) {
            if (active_) throw std::runtime_error("dynamic_scratch_restarted");
            descriptor_ = args.rdi;
            callback_ = callback(engine, descriptor_);
            surface_ = surface;
            active_ = true;
            ready_ = released_ = false;
            next_patch_ = PatchOp::payload;
        } else if (!active_ || args.rdi != descriptor_) {
            throw std::runtime_error("invalid_dynamic_scratch_descriptor");
        }
        if (op == ScratchOp::release) surface_ = args.rsi == 0x2d;
        const auto result = agc_scratch(engine, args, op, descriptor_, callback_, surface_);
        if (op == ScratchOp::wait) ready_ = true;
        return result;
    }

    bool copy(cpu::Engine& engine, const cpu::Registers& args) {
        if (!ready_) return false;
        constexpr auto bytes = sizeof(scratch_words);
        if (args.rsi != descriptor_ + 56 || args.rdx != bytes) return false;
        if (!args.rdi || args.rdi % 4 || !engine.gpu_readable(args.rdi, bytes))
            throw std::runtime_error("invalid_dynamic_scratch_copy");
        std::array<uint8_t, 8> saved_dcb{};
        if (!args.rsp || engine.memory().read(args.rsp + 8, saved_dcb) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_dynamic_scratch_copy_frame");
        dcb_ = std::bit_cast<uint64_t>(saved_dcb);
        validate_dcb(engine, dcb_, args.rdi);
        acquire_buffer_.pin(engine, dcb_);
        std::array<uint8_t, bytes> source{};
        if (engine.memory().read(args.rsi, source) != cpu::CopyResult::ok ||
            source != std::bit_cast<decltype(source)>(scratch_template(surface_)))
            throw std::runtime_error("invalid_dynamic_scratch_source");
        services::guest_memcpy(engine.memory(), args.rdi, args.rsi, args.rdx);
        relocated_ = args.rdi;
        ready_ = false;
        patch_pending_ = true;
        next_patch_ = PatchOp::payload;
        return true;
    }

    uint64_t patch(cpu::Engine& engine, const cpu::Registers& args, PatchOp op) {
        if (!patch_pending_ || !relocated_ || op != next_patch_)
            throw std::runtime_error("invalid_dynamic_scratch_patch");
        acquire_buffer_.verify(engine, dcb_);
        const auto result = agc_patch(engine, args, op, relocated_, surface_);
        if (op == PatchOp::release) {
            released_ = true;
            patch_pending_ = false;
            acquire_label_ = (relocated_ + 11) & ~uint64_t{7};
        } else {
            next_patch_ = op == PatchOp::payload ? PatchOp::write :
                           op == PatchOp::write ? PatchOp::wait : PatchOp::release;
        }
        return result;
    }

    uint64_t acquire(cpu::Engine& engine, const cpu::Registers& args) {
        if (!active_) return agc_acquire_standalone(engine, args);
        if (!released_) throw std::runtime_error("invalid_dynamic_scratch_acquire");
        acquire_buffer_.verify(engine, args.rdi);
        const bool range = acquire_label_ != 0;
        const auto result = agc_acquire(engine, args, acquire_label_, surface_);
        acquire_buffer_.appended(range);
        if (range) acquire_label_ = 0;
        else reset();
        return result;
    }
};
}
