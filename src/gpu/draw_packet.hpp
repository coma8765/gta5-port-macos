#pragma once

#include "gpu/commands.hpp"

namespace ps5::gpu {
struct DrawState {
    Address base{}, predicate{};
    Word capacity{}, type{}, instances{1};

    // A new base can precede a change in width or capacity. Check the
    // combined range only when a draw consumes the current state.
    bool update(std::span<const Word> p, std::size_t offset) {
        if (p.empty()) throw Error{"truncated_packet", offset};
        switch ((p[0] >> 8) & 0xff) {
        case 0x13: // INDEX_BUFFER_SIZE
            if (p[0] != 0xc0001300 || p.size() != 2 || !p[1])
                throw Error{"invalid_index_capacity", offset};
            capacity = p[1];
            break;
        case 0x26: { // INDEX_BASE
            if (p[0] != 0xc0012600 || p.size() != 3)
                throw Error{"invalid_index_base", offset};
            const Address address = p[1] | (Address(p[2]) << 32);
            if (!address || address >= limit)
                throw Error{"invalid_index_base", offset, address};
            base = address;
            break;
        }
        case 0x2f: // NUM_INSTANCES
            if (p[0] != 0xc0002f00 || p.size() != 2 || !p[1])
                throw Error{"invalid_instances", offset};
            instances = p[1];
            break;
        case 0x7a: // SET_UCONFIG_REG_INDEX
            if (p.size() < 2) throw Error{"truncated_packet", offset};
            if (p[1] != 0x20000243) return false;
            if (p[0] != 0xc0017a00 || p.size() != 3 || !index_width(p[2]))
                throw Error{"invalid_index_type", offset};
            type = p[2];
            break;
        case 0x20: { // SET_PREDICATION, nonzero u64 or disable
            if (p[0] != 0xc0022000 || p.size() != 4)
                throw Error{"invalid_predicate", offset};
            const Address address = p[2] | (Address(p[3]) << 32);
            if (p[1] != (address ? 0x31100u : 0x1100u) || address % 16 || address >= limit)
                throw Error{"invalid_predicate", offset, address};
            predicate = address;
            break;
        }
        default:
            return false;
        }
        return true;
    }

    DrawPacket decode(std::span<const Word> p, std::size_t offset) const {
        if (p.empty()) throw Error{"truncated_packet", offset};
        DrawPacket draw;
        draw.instances = instances;
        draw.predicated = p[0] & 1;
        if (draw.predicated) {
            if (!predicate) throw Error{"missing_predicate", offset};
            draw.predicate = predicate;
        }
        draw.initiator = p.back();
        switch (p[0] & ~1u) {
        case 0xc0012d00: // DRAW_INDEX_AUTO
            if (p.size() != 3) throw Error{"invalid_draw", offset};
            draw.automatic = true;
            draw.count = p[1];
            break;
        case 0xc0033500: // DRAW_INDEX_OFFSET_2
            if (p.size() != 5 || p[1] != p[3]) throw Error{"invalid_draw", offset};
            draw.base = base;
            draw.capacity = capacity;
            draw.first = p[2];
            draw.count = p[3];
            break;
        case 0xc0042700: // DRAW_INDEX_2 supplies its own base and capacity.
            if (p.size() != 6) throw Error{"invalid_draw", offset};
            draw.base = p[2] | (Address(p[3]) << 32);
            draw.capacity = p[1];
            draw.count = p[4];
            break;
        default:
            throw Error{"invalid_draw", offset};
        }
        if (!draw.count || !instances || (draw.initiator & ~0x20u) != (draw.automatic ? 2u : 0u))
            throw Error{"unsupported_draw", offset};
        if (draw.automatic) return draw;
        draw.width = index_width(type);
        if (!draw.width) throw Error{"invalid_index_type", offset};
        const Address extent = Address(draw.capacity) * draw.width;
        if (!draw.base || draw.base % draw.width || draw.base > limit - extent ||
            draw.first > draw.capacity || draw.count > draw.capacity - draw.first)
            throw Error{"invalid_index_extent", offset, draw.base, extent};
        draw.address = draw.base + Address(draw.first) * draw.width;
        draw.bytes = Address(draw.count) * draw.width;
        return draw;
    }

private:
    static constexpr Address limit = Address{1} << 48;
    static constexpr Word index_width(Word control) {
        // Swap bits do not change element size. The raw UC register stays
        // in the event snapshot for consumers that implement byte swapping.
        switch (control & ~0xc0u) {
        case 0x400: return 2;
        case 0x401: return 4;
        case 0x402: return 1;
        default: return 0;
        }
    }
};
}
