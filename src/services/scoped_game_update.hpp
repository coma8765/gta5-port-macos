#pragma once

#include "ps5/cpu.hpp"
#include "services/scoped_system_extra.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs data/stubs/by_library/libSceGameUpdate.txt.
inline constexpr std::array<std::string_view, 6> scoped_game_update_nids{
    "YJtKLttI9fM", "NSH-C-OmoNI", "UvcvKaFvupA", "LYVV9z8+owM", "bcCyjHN5sn0", "0g0+Oq9xcI0"
};

// AnyPS5 7251c7a8 libSceGameUpdate/Export.cpp and core/libs/SceTypes.hpp.
// Offline synchronous checks report neither title nor add-on updates.
class ScopedGameUpdate {
    static constexpr uint32_t not_initialized = 0x80412801, already_initialized = 0x80412802,
                              invalid = 0x80412803, invalid_size = 0x80412804,
                              not_found = 0x80412805, too_many = 0x80412806;
    static constexpr uint32_t first = 0x20000000, last = 0x2fffffff;
    bool initialized{};
    std::array<uint32_t, 8> requests{};
    uint32_t next = first;

    uint32_t create_request() {
        if (!initialized) return not_initialized;
        auto slot = std::ranges::find(requests, 0u);
        if (slot == requests.end()) return too_many;
        // The ID sequence survives termination. Skip live IDs on wraparound.
        while (true) {
            const auto id = next;
            next = next == last ? first : next + 1;
            if (std::ranges::find(requests, id) == requests.end()) {
                *slot = id;
                return id;
            }
        }
    }

public:
    template<class A> void checkpoint(A& ar) { ar(initialized, requests, next); }

    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        static_assert(std::endian::native == std::endian::little);
        const auto& [init, term, create, check, remove, latest] = scoped_game_update_nids;
        if (nid == init) {
            if (initialized) return already_initialized;
            initialized = true;
            return 0;
        }
        if (nid == term) {
            if (!initialized) return not_initialized;
            initialized = false;
            requests.fill(0);
            return 0;
        }
        if (nid == create) return create_request();
        if (nid == latest) {
            if (!r.rsi || !r.rdx) return invalid;
            if (!initialized) return not_initialized;
            // GetAddcontLatestVersion leaves the version untouched when found is false.
            std::array<uint8_t, 20> label{};
            if (!scoped_io::get(memory, r.rsi, label) || r.rdx > UINT64_MAX - 8 ||
                !scoped_io::put(memory, r.rdx + 8, uint8_t{})) return invalid;
            return 0;
        }
        if (nid != check && nid != remove) throw std::runtime_error("unsupported_game_update_call");
        const auto id = uint32_t(r.rdi);
        if (!id || id > INT32_MAX) return not_found;

        // Check validates both complete structures before looking up a positive ID.
        using Block = std::array<uint8_t, 0x30>;
        Block result{};
        if (nid == check) {
            Block param{};
            const auto read = [&](uint64_t address, Block& block) {
                return address <= UINT64_MAX - (block.size() - 1) &&
                       memory.read(address, block) == cpu::CopyResult::ok;
            };
            if (!r.rsi || !r.rdx || !read(r.rsi, param) || !read(r.rdx, result)) return invalid;
            const auto size = [](const Block& block) {
                return std::bit_cast<std::array<uint64_t, 6>>(block)[0];
            };
            if (size(param) != param.size() || size(result) != result.size()) return invalid_size;
            // The option and all nine reserved words must be zero.
            if (std::any_of(param.begin() + 8, param.end(), [](uint8_t b) { return b != 0; }))
                return invalid;
        }
        if (!initialized) return not_initialized;
        auto slot = std::ranges::find(requests, id);
        if (slot == requests.end()) return not_found;
        if (nid == remove) {
            *slot = 0;
            return 0;
        }
        result[8] = result[9] = 0;
        return memory.write(r.rdx, result) == cpu::CopyResult::ok ? 0 : invalid;
    }
};
} // namespace ps5::services
