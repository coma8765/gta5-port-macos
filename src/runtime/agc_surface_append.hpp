#pragma once
#include "runtime/agc_draw_auto.hpp"
#include "runtime/agc_viewport.hpp"
#include "services/memory.hpp"

namespace ps5::runtime {
// A queue reset can reuse the same descriptor and backing address.
struct CommandAllocation {
    uint64_t descriptor{}, base{}, generation{}, end{}, tail{};
    bool operator==(const CommandAllocation&) const = default;
};

// The session must authorize the registered color-target callback and
// current command cursor before supplying the site and allocation.
class SurfaceAppend {
    struct Producer {
        CommandAllocation allocation;
        uint64_t sp, source, layout, resume, parent_resume;
        bool operator==(const Producer&) const = default;
    };
    std::optional<Producer> producer;
    RegisterList list{};

public:
    static constexpr uint64_t pairs = 16;
    static constexpr uint64_t size = pairs * 8;

    uint64_t apply(cpu::Engine& engine, CommandAllocation allocation, const PlatformCall& call,
                   const cpu::Registers& args, uint64_t layout, RegisterList& active, PublishedList& saved) {
        const bool add = call.service == Service::cx_add;
        const auto pending = add ? pairs : 0;
        if ((!add && call.service != Service::cx_copy) || call.output != pairs || !call.callers ||
            args.rsp != call.rsp || !allocation.descriptor || !allocation.base || !allocation.generation ||
            !layout || bool(producer) != add || !active.packet || !active.table ||
            active.pending != pending || active.drawn || active.count > active.capacity ||
            pairs > active.capacity - active.count || active.capacity > saved.bytes.size() / 8 ||
            active.table > UINT64_MAX - active.capacity * 8 ||
            saved.list.packet != active.packet || saved.list.table != active.table ||
            saved.list.capacity != active.capacity || saved.list.count != active.count ||
            saved.list.pending != pending || saved.list.drawn)
            throw std::runtime_error("invalid_surface_append");
        const Producer current{allocation, call.rsp, call.source, layout,
                               call.callers->resume, call.callers->parent_resume};
        if (add && (*producer != current || list.packet != active.packet || list.table != active.table ||
                    list.count != active.count || list.capacity != active.capacity))
            throw std::runtime_error("invalid_surface_append_owner");
        constexpr uint64_t allocation_size = 4 * 1024 * 1024;
        if (!allocation.end || !allocation.tail ||
            !valid_command_buffer(engine, allocation.descriptor, allocation.base, allocation.end, false, allocation.tail) ||
            active.packet < allocation.base || active.packet > allocation.end ||
            allocation.end - active.packet < sizeof(indirect::Packet) ||
            active.table < allocation.tail || active.table + active.capacity * 8 > allocation.base + allocation_size)
            throw std::runtime_error("invalid_surface_append_allocation");
        indirect::verify_list(engine, active.packet, indirect::cx, active.table, active.count);
        const auto offset = active.count * 8;
        const auto destination = active.table + offset;
        if ((destination < active.packet + sizeof(indirect::Packet) && active.packet < destination + size) ||
            !saved.retained(engine) || !valid_viewport<pairs>(engine, layout, call.source, destination, add))
            throw std::runtime_error("invalid_surface_append_bytes");
        if (add) {
            if (args.rdi != active.packet || args.rsi != pairs)
                throw std::runtime_error("invalid_surface_append_count");
            const auto result = agc_cx_add(engine, args);
            active.count += pairs;
            active.pending = 0;
            saved.list = active;
            producer.reset();
            return result;
        }
        if (args.rdi != destination || args.rsi != call.source || args.rdx != size)
            throw std::runtime_error("invalid_surface_append_copy");
        std::array<uint8_t, size> bytes{};
        if (engine.memory().read(call.source, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_surface_append_bytes");
        const auto result = services::guest_memcpy(engine.memory(), destination, call.source, size);
        std::copy(bytes.begin(), bytes.end(), saved.bytes.begin() + offset);
        list = active;
        active.pending = saved.list.pending = pairs;
        producer = current;
        return result;
    }
};
}
