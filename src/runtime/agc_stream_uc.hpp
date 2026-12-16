#pragma once
#include "runtime/agc_copy_guard.hpp"
#include "runtime/agc_uc_pair.hpp"
#include "services/memory.hpp"

#include <algorithm>
#include <stop_token>
#include <utility>

namespace ps5::runtime {
// One pending pair for the session. Only a verified stream copy requires
// publication on the very next dispatch, including across early continues.
class StreamUcSequence {
    PendingUcPair pair;
    enum class Phase { ordinary, copied, due } phase{};

    static void check_list(cpu::Engine& engine, const RegisterList& active,
                           const PublishedList& saved, uint64_t pending) {
        const auto& list = saved.list;
        if (!active.packet || !active.table || active.drawn || list.drawn ||
            active.packet != list.packet || active.table != list.table ||
            active.count != list.count || active.capacity != list.capacity ||
            active.pending != pending || list.pending != pending ||
            active.count >= active.capacity || active.capacity > saved.bytes.size() / sizeof(UcPair) ||
            active.table > UINT64_MAX - active.capacity * sizeof(UcPair) ||
            !saved.retained(engine) ||
            (active.table < active.packet + sizeof(indirect::Packet) &&
             active.packet < active.table + (active.count + 1) * sizeof(UcPair)))
            throw std::runtime_error("changed_published_registers");
    }

public:
    void begin(const std::stop_token& cancel) {
        if (phase == Phase::due || (phase == Phase::copied && cancel.stop_requested())) *this = {};
        else if (phase == Phase::copied) phase = Phase::due;
    }

    // The normal caller, ownership and pair checks have already succeeded.
    // Stage all bookkeeping before the single checked guest write.
    uint64_t copy_stream(cpu::Engine& engine, const cpu::Registers& args, uint64_t source,
                         UcOwner owner, RegisterList& active, PublishedList& saved,
                         const std::stop_token& cancel) {
        indirect::verify_copy(engine, active.packet, indirect::uc, active.table, active.count, active.pending);
        check_list(engine, active, saved, 0);
        const auto offset = active.count * sizeof(UcPair);
        if (cancel.stop_requested() || args.rsi != source || args.rdx != sizeof(UcPair) ||
            args.rdi != active.table + offset || !owner.context || !owner.target ||
            !engine.gpu_readable(args.rdi, sizeof(UcPair)))
            throw std::runtime_error("invalid_register_copy");
        std::array<uint8_t, sizeof(UcPair)> bytes{};
        if (engine.memory().read(source, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_uc_pair_copy");
        auto next = active;
        next.pending = 1;
        auto staged = pair;
        staged.copied(args.rsp, source, std::bit_cast<uint64_t>(bytes), owner, next);
        const auto result = services::guest_memcpy(engine.memory(), args.rdi, source, args.rdx);
        pair = staged;
        phase = Phase::copied;
        active = next;
        // The session is paused. Keep the verified source snapshot without
        // another fallible guest read after the write.
        std::copy(bytes.begin(), bytes.end(), saved.bytes.begin() + offset);
        saved.list.pending = 1;
        return result;
    }

    void copied(uint64_t sp, uint64_t source, uint64_t word, UcOwner owner, const RegisterList& active) {
        pair.copied(sp, source, word, owner, active);
    }

    uint64_t add(cpu::Engine& engine, const cpu::Registers& args, uint64_t source, uint64_t word,
                 UcOwner owner, RegisterList& active, PublishedList* stream,
                 const std::stop_token& cancel) {
        const auto prior = std::exchange(phase, Phase::ordinary);
        try {
            if (prior != Phase::ordinary || stream) {
                if (!stream || prior != Phase::due || cancel.stop_requested())
                    throw std::runtime_error("invalid_uc_pair_add");
                check_list(engine, active, *stream, 1);
            }
            const auto status = pair.add(engine, args, source, word, owner, active);
            if (stream) {
                // The retained snapshot already contains the checked suffix.
                ++active.count;
                active.pending = 0;
                stream->list = active;
            }
            return status;
        } catch (...) {
            if (prior != Phase::ordinary) pair = {};
            throw;
        }
    }
};
}
