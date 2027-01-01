#pragma once

#include <bit>
#include "gpu/shader/program_sections.hpp"
#include "../../experiments/live/scoped_extra_inputs.hpp"
#include "../../experiments/live/scoped_image_store.hpp"
#include "../../experiments/live/scoped_indirect.hpp"
#include "../../experiments/live/scoped_texel.hpp"

namespace ps5::gpu::call_detail {
static_assert(std::endian::native == std::endian::little);
using namespace ps5::runtime::live_profile;

inline void require(bool valid) {
    if (!valid) throw Error{"unsupported_operation", 0};
}

inline bool overlaps(BufferRange a, BufferRange b) {
    return a.bytes && b.bytes && (a.address <= b.address ? b.address - a.address < a.bytes
                                                        : a.address - b.address < b.bytes);
}

// Pre-execution PS5S ranges. A scalar load may occupy part of a single
// allocation. Code, the predicate and the child need exact owners.
struct Evidence {
    std::span<const Snapshot> memory;
    BufferRange child, predicate;
    std::vector<BufferRange> writes, inputs;

    void protect(BufferRange range) {
        stable(range);
        inputs.push_back(range);
    }

    void stable(BufferRange range) const {
        check_resource_range(range.address, range.bytes);
        for (auto write : writes) require(!overlaps(write, range));
    }

    void separate(BufferRange range) const {
        for (auto read : inputs) require(!overlaps(read, range));
    }

    void record_write(BufferRange range) {
        stable(range);
        separate(range);
        writes.push_back(range);
    }

    auto exact(BufferRange range) const {
        stable(range);
        const auto it = std::ranges::find(memory, range.address, &Snapshot::address);
        require(it != memory.end() && it->data.size() == range.bytes);
        return it->data;
    }

    auto read_exact(BufferRange range) {
        const auto bytes = exact(range);
        inputs.push_back(range);
        return bytes;
    }

    // Match one relocated compute registration. Decode only a bounded
    // prefix, through the store kernel's terminal instruction.
    auto program(const CommandEvent& launch) {
        using namespace program_detail;
        const auto low = launch.require(0x2e0c), high = launch.require(0x2e0d);
        require(high <= 255 && (low || high));
        const Address entry = (Address(high) << 40) | (Address(low) << 8);
        std::array<Word, 15> code{};
        bool found = false;
        for (auto [address, data] : memory) {
            const auto size = data.size();
            if (size < 96 || address == child.address || data[90] ||
                std::memcmp(data.data(), "1234", 4)) continue;
            Resource header{address, {data.begin(), data.begin() + 96}};
            const auto base = read_field(header, 16, 8);
            const auto length = read_field(header, 68, 4);
            if (entry < base || (entry != base && entry - base >= length)) continue;
            require(!found && entry == base && address && !(address % 8) && !(size % 8) &&
                    size <= 65536 && read_field(header, 4, 4) == 24 &&
                    read_field(header, 64, 4) == size && !(length % 16) &&
                    length >= sizeof(code) && length <= (512u << 10) && entry != child.address);
            protect({address, size});
            protect({entry, size_t(length)});
            header.bytes.assign(data.begin(), data.end());
            require(relocated_program(header, 0x20c, low, high, Sections::indexed));
            const auto bytes = exact({entry, size_t(length)});
            std::memcpy(code.data(), bytes.data(), sizeof(code));
            found = true;
        }
        require(found);
        return code;
    }

    BufferRange store(const CommandEvent& launch, std::span<const Word> user) {
        using K = ScopedExtraKernel;
        const auto code = program(launch);
        const auto kind = decode_scoped_extra(code);
        const bool rgba = decode_scoped_image_store(code);
        const bool buffer = kind == K::buffer_x;
        require((rgba || buffer || kind == K::image_x) && user.size() == (buffer ? 8 : 12) &&
                launch.require(0x2e07) == (buffer ? 64 : 8) && launch.require(0x2e08) == (buffer ? 1 : 8) &&
                launch.require(0x2e09) == 1 &&
                launch.require(0x2e12) == (buffer ? 0x402c0040 : rgba ? 0x402c0081 : 0x402c0080) &&
                launch.require(0x2e13) == (buffer ? 0x90 : 0xb98) &&
                !launch.thread_dimensions && launch.dispatch_y == 1 && launch.dispatch_z == 1);
        const auto scalar = rgba ? scoped_image_store_input(code, user) : scoped_extra_input(code, user);
        require(scalar && !overlaps(*scalar, child) && !overlaps(*scalar, predicate));
        protect(*scalar);
        const auto bytes = resource_range(scalar->address, scalar->bytes, memory);
        if (buffer) {
            const Address base = user[0] | (Address(user[1] & 65535) << 32);
            require(base && !(base % 4) && user[1] >> 16 == 4 && user[2] == 64ull * launch.count &&
                    user[2] <= max_submission_bytes / 4 && user[3] == 0x14204);
            return {base, 4ull * user[2]};
        }
        require(launch.count == 1 && user[3] >> 28 == 13 && (((user[1] >> 20) & 511) == 5) == !rgba);
        std::array<Word, 4> raw{};
        std::memcpy(raw.data(), bytes.data(), bytes.size());
        const auto texel = encode_scoped_texel(user.first(8), raw);
        return {texel.address, texel.size};
    }
};
}
