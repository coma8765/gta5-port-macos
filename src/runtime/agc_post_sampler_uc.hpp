#pragma once
#include "runtime/agc_surface_append.hpp"
#include "runtime/agc_uc_pair.hpp"

#include <algorithm>
#include <stop_token>
#include <utility>

namespace ps5::runtime {
// The session supplies an origin only after checking the executed call's
// receiver, target, caller frame and each service binding. The transaction
// owns the list suffix, and the session owns the immediate-next-service gate.
class PostSamplerUc {
public:
    struct Origin {
        CommandAllocation allocation;
        uint64_t invocation{}, source{}, layout{};
        bool operator==(const Origin&) const = default;
    };

private:
    static constexpr uint32_t topology = 4;
    static constexpr uint64_t topology_offset = 0x41c;
    using Bytes = std::array<uint8_t, sizeof(UcPair)>;

    struct Staged {
        Origin origin;
        uint64_t sp;
        RegisterList list;
        Bytes suffix;
    };
    std::optional<Staged> staged;
    bool claimed{};

    static bool same_list(const RegisterList& left, const RegisterList& right) {
        return left.packet == right.packet && left.table == right.table &&
               left.count == right.count && left.pending == right.pending &&
               left.capacity == right.capacity && left.drawn == right.drawn;
    }

    static uint64_t verify_list(cpu::Engine& engine, Origin origin, CommandAllocation current,
                                const RegisterList& active, const PublishedList& saved, uint64_t pending) {
        constexpr uint64_t allocation_size = 4 * 1024 * 1024;
        if (current != origin.allocation || !origin.invocation || !current.generation ||
            !current.end || !current.tail || active.drawn || active.pending != pending ||
            !same_list(active, saved.list) || active.count >= active.capacity ||
            active.capacity > saved.bytes.size() / sizeof(UcPair) ||
            !valid_command_buffer(engine, current.descriptor, current.base, current.end, false, current.tail) ||
            active.packet < current.base || active.packet > current.end ||
            current.end - active.packet < sizeof(indirect::Packet) || active.table < current.tail ||
            active.table > current.base + allocation_size ||
            current.base + allocation_size - active.table < active.capacity * sizeof(UcPair))
            throw std::runtime_error("invalid_post_sampler_uc_list");
        indirect::verify_list(engine, active.packet, indirect::uc, active.table, active.count);
        const auto destination = active.table + active.count * sizeof(UcPair);
        if (!saved.retained(engine) || !engine.gpu_readable(destination, sizeof(UcPair)))
            throw std::runtime_error("changed_post_sampler_uc_list");
        return destination;
    }

    static Bytes read_source(cpu::Engine& engine, Origin origin) {
        auto& memory = engine.memory();
        Bytes layout{}, source{};
        std::array<uint8_t, sizeof(uint32_t)> state{};
        if (!origin.source || origin.source > UINT64_MAX - (source.size() - 1) ||
            !origin.layout || origin.layout > UINT64_MAX - (layout.size() - 1) ||
            origin.allocation.descriptor > UINT64_MAX - topology_offset - (state.size() - 1) ||
            memory.read(origin.layout, layout) != cpu::CopyResult::ok ||
            memory.read(origin.allocation.descriptor + topology_offset, state) != cpu::CopyResult::ok ||
            std::bit_cast<uint32_t>(state) != topology ||
            memory.read(origin.source, source) != cpu::CopyResult::ok ||
            std::bit_cast<UcPair>(source) != expected_uc_pair(std::bit_cast<UcPair>(layout), topology))
            throw std::runtime_error("invalid_post_sampler_uc_source");
        return source;
    }

public:
    bool pending() const { return staged.has_value(); }
    void reset() { *this = {}; }

    uint64_t copy(cpu::Engine& engine, const cpu::Registers& args, Origin origin, CommandAllocation current,
                  RegisterList& active, PublishedList& saved, std::stop_token cancel) {
        if (std::exchange(claimed, true)) {
            staged.reset();
            throw std::runtime_error("invalid_post_sampler_uc_order");
        }
        if (cancel.stop_requested() || (args.rsp & 15) != 8 || args.rsi != origin.source ||
            args.rdx != sizeof(UcPair))
            throw std::runtime_error("invalid_post_sampler_uc_copy");
        const auto destination = verify_list(engine, origin, current, active, saved, 0);
        const auto distance = origin.source > destination ? origin.source - destination : destination - origin.source;
        if (args.rdi != destination || distance < sizeof(UcPair))
            throw std::runtime_error("invalid_post_sampler_uc_copy");
        const auto bytes = read_source(engine, origin);
        if (cancel.stop_requested()) throw std::runtime_error("invalid_post_sampler_uc_copy");

        const auto result = services::guest_memcpy(engine.memory(), destination, origin.source, args.rdx);
        active.pending = saved.list.pending = 1;
        std::ranges::copy(bytes, saved.bytes.begin() + active.count * sizeof(UcPair));
        staged = Staged{origin, args.rsp, active, bytes};
        return result;
    }

    uint64_t add(cpu::Engine& engine, const cpu::Registers& args, Origin origin, CommandAllocation current,
                 RegisterList& active, PublishedList& saved, std::stop_token cancel) {
        claimed = true;
        const auto copy = std::exchange(staged, std::nullopt);
        if (!copy || cancel.stop_requested() || copy->origin != origin || copy->sp != args.rsp ||
            args.rdi != active.packet || args.rsi != 1 || !same_list(active, copy->list))
            throw std::runtime_error("invalid_post_sampler_uc_add");
        verify_list(engine, origin, current, active, saved, 1);
        const auto suffix = std::span(saved.bytes).subspan(active.count * sizeof(UcPair), sizeof(UcPair));
        if (!std::ranges::equal(copy->suffix, suffix) || copy->suffix != read_source(engine, origin) ||
            cancel.stop_requested())
            throw std::runtime_error("changed_post_sampler_uc_source");

        const auto result = agc_uc_add(engine, args);
        ++active.count;
        active.pending = 0;
        saved.list = active;
        return result;
    }
};
}
