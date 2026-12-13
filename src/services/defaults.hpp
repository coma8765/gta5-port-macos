#pragma once

#include "ps5/cpu.hpp"
#include "services/agc_measured.hpp"
#include "services/libc_binding.hpp"

#include <bit>
#include <cstring>
#include <stdexcept>

namespace ps5::services {
inline constexpr auto agc_defaults_nid = "2JtWUUiYBXs";
inline constexpr auto agc_internal_nid = "wRbq6ZjNop4";

inline bool agc_defaults_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceAgc.prx", agc_defaults_nid);
}

inline bool agc_internal_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceAgc.prx", agc_internal_nid);
}

// sceAgcGetRegisterDefaults2 and sceAgcGetRegisterDefaults2Internal.
// https://github.com/project-oops/obSCEne/blob/de5efc406319ade18df00654025494804405a7fb/src/probe/sections/agc.c#L26452-L26616
// Reconstruct pointers entirely in guest address space. Preserve measured
// counts even where a table walk could only establish a prefix of the data.
class Defaults {
public:
    static constexpr uint64_t public_base = 0x51000000, internal_base = 0x51200000;

private:
    static constexpr uint64_t page = 0x4000;
    using Pair = agc_measured::Pair;
    struct Descriptor {
        std::array<uint64_t, 4> tables{};
        std::array<uint32_t, 4> counts{};
        uint64_t records{};
        uint32_t count{}, reserved{};
    };
    static_assert(std::endian::native == std::endian::little);
    static_assert(sizeof(Descriptor) == 64 && sizeof(Pair) == 8);

    // Each segment ends immediately before an unmapped 16 KiB guard.
    // Segment 4 contains the independently measured public bank 0 slot 83.
    static constexpr uint64_t end(uint64_t base, size_t segment) {
        return base + (3 + 2 * segment) * page;
    }

    template<size_t N>
    struct Layout {
        Descriptor header{};
        std::array<std::array<uint32_t, 3>, N> records{};
        std::array<uint64_t, N> slots{};
        std::array<size_t, 5> first{};
        std::array<size_t, 5> used{};
    };

    template<size_t N>
    static consteval auto build(uint64_t base, const std::array<agc_measured::Record, N>& source,
                                std::array<size_t, 4> slots, std::array<size_t, 5> known) {
        Layout<N> result;
        auto& header = result.header;
        header.records = base + sizeof(Descriptor);
        header.count = N;
        size_t index = 0;
        for (size_t bank = 0; bank < slots.size(); ++bank) {
            if (slots[bank]) header.tables[bank] = base + 4096 + index * 8;
            for (size_t slot = 0; slot < slots[bank]; ++slot, ++index) {
                const auto& r = source.at(index);
                const auto segment = bank == 0 && slot == 83 ? 4 : bank;
                auto& used = result.used[segment];
                if (!used) result.first[segment] = r.first;
                if ((r.location & 0x3ff) != 4 * slot + bank || !r.known || r.known > r.requested ||
                    r.first != result.first[segment] + used || r.first + size_t(r.known) > agc_measured::pairs.size() ||
                    (r.known < r.requested && used + r.known != known[segment]))
                    throw "invalid measured AGC record";
                result.records[index] = {r.key, r.location, 0};
                header.counts[bank] += r.requested;
                const size_t extra = base == internal_base && bank == 3 ? 1 : 0;
                result.slots[index] = end(base, segment) - (known[segment] + extra - used) * sizeof(Pair);
                used += r.known;
            }
        }
        if (index != N || result.used != known) throw "incomplete measured AGC table";
        return result;
    }

    // The probe reports only the first two pairs of internal bank 3 slot 2.
    // Model the third with the GE_USER_VGPR_EN reset value. Keep this
    // separate from the measured header and require the exact layout.
    // https://github.com/OpenAGC/OpenAGC/blob/3c7e8072f0d7684e930454794fd5c02056946d73/src/register_defaults_v11.c#L1375-L1379
    // https://github.com/torvalds/linux/blob/v6.15/drivers/gpu/drm/amd/include/asic_reg/gc/gc_10_3_0_default.h#L3595
    static constexpr auto internal_bank = [] {
        constexpr auto last = agc_measured::internal_records.back();
        static_assert(last.key == 0x929fd95d && last.location == 0x40c0b &&
                      last.known == 2 && last.requested == 3 && last.first == 698);
        std::array<Pair, 6> bank{};
        for (size_t i = 0; i < 5; ++i) bank[i] = agc_measured::pairs[695 + i];
        bank.back() = Pair{0x262, 0};
        return bank;
    }();

    static void visit(bool internal, auto block) {
        static constexpr auto external = build(public_base, agc_measured::public_records,
                                               {84, 32, 21, 0}, {454, 162, 56, 0, 2});
        static constexpr auto local = build(internal_base, agc_measured::internal_records,
                                            {8, 12, 1, 3}, {8, 12, 1, 5, 0});
        const auto base = internal ? internal_base : public_base;
        auto emit = [&](const auto& layout) {
            auto bytes = [](const auto& value) {
                return std::span(reinterpret_cast<const uint8_t*>(&value), sizeof(value));
            };
            block(base, bytes(layout.header));
            block(layout.header.records, bytes(layout.records));
            block(base + 4096, bytes(layout.slots));
            for (size_t i = 0; i < layout.used.size(); ++i) {
                if (internal && i == 3) {
                    block(end(base, i) - sizeof(internal_bank), bytes(internal_bank));
                    continue;
                }
                const auto size = layout.used[i] * sizeof(Pair);
                if (size) block(end(base, i) - size,
                                bytes(agc_measured::pairs).subspan(layout.first[i] * sizeof(Pair), size));
            }
        };
        if (internal) emit(local);
        else emit(external);
    }

public:
    // Loader-only setup, before guest execution. Fail if a guard already
    // intersects a guest mapping. Data pages are never writable or executable.
    static void map(cpu::Engine& engine) {
        for (bool internal : {false, true}) {
            const auto base = internal ? internal_base : public_base;
            engine.map(base, page, 4);
            visit(internal, [&](uint64_t address, std::span<const uint8_t> bytes) {
                if (address >= base + page) {
                    const auto guard = address + bytes.size();
                    std::array<uint8_t, 1> byte{};
                    for (size_t i = 0; i < page; i += 4096)
                        if (engine.memory().read(guard + i, byte) != cpu::CopyResult::unmapped)
                            throw std::runtime_error("agc_defaults_guard_collision");
                    engine.map(guard - page, page, 4);
                }
                engine.write(address, bytes);
            });
        }
    }

    static uint64_t get(cpu::Engine& engine, uint64_t version, bool internal) {
        if (version != 13) throw std::runtime_error("unsupported_agc_version");
        visit(internal, [&](uint64_t address, std::span<const uint8_t> expected) {
            std::array<uint8_t, 4096> bytes;
            if (expected.size() > bytes.size() ||
                engine.memory().read(address, std::span(bytes).first(expected.size())) != cpu::CopyResult::ok ||
                std::memcmp(bytes.data(), expected.data(), expected.size()) != 0)
                throw std::runtime_error("invalid_agc_defaults");
        });
        return internal ? internal_base : public_base;
    }
};
}
