#pragma once

#include "services/agc.hpp"
#include "services/agc7_data.hpp"
#include "services/defaults.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace ps5::services {
// AnyPS5 7251c7a8 libSceAgc/{DcbState/src/Init,Command/src/RegisterDefaults}.cpp.
// The compact GetRegisterDefaults2 ABI uses 12-byte type entries. All
// addresses below refer to the guest. No pointers into host storage escape.
class ScopedAgc {
public:
    template<class A> void checkpoint(A& ar) {
        ar(original, slot7);
        if (slot7 > 2 || (slot7 == 2 && !original.initialized()))
            throw std::runtime_error("invalid_agc_checkpoint");
    }

    static constexpr uint64_t public_base = 0x51400000, internal_base = 0x51600000;
private:
    static constexpr uint64_t page = 0x4000;
    Agc original;
    uint8_t slot7{}; // One-based CX slot, zero until v7 is initialized.
    struct Header {
        std::array<uint64_t, 4> tables{};
        std::array<uint32_t, 4> counts{};
        uint64_t records{};
        uint32_t count{}, reserved{};
    };
    static_assert(sizeof(Header) == 64 && sizeof(agc7::Pair) == 8);

    static void visit(bool internal, auto emit) {
        const auto base = internal ? internal_base : public_base;
        const auto& banks = internal ? agc7::internal_banks : agc7::public_banks;
        const std::span<const agc7::Record> types = internal ?
            std::span<const agc7::Record>(agc7::internal_records) : std::span<const agc7::Record>(agc7::public_records);
        std::array<uint8_t, page> descriptor{};
        Header header{};
        header.records = base + sizeof(header);
        header.count = types.size();
        size_t cursor = sizeof(header);
        for (const auto& type : types) {
            const uint32_t words[]{type.key, type.location, 0};
            std::memcpy(descriptor.data() + cursor, words, sizeof(words));
            cursor += sizeof(words);
        }
        static_assert(sizeof(Header) + 12 * agc7::public_records.size() <= 4096);
        static_assert(agc7::internal_records.size() <= agc7::public_records.size());
        cursor = 4096;
        for (size_t bank = 0; bank < banks.size(); ++bank) {
            const auto& [regs, ptrs] = banks[bank];
            if (regs.empty()) continue;
            const auto end = base + (3 + 2 * bank) * page;
            if (regs.size_bytes() > page || ptrs.size() > (page - cursor) / sizeof(uint64_t))
                throw std::runtime_error("invalid_agc_defaults");
            const auto start = end - regs.size_bytes();
            header.tables[bank] = base + cursor;
            header.counts[bank] = regs.size();
            for (auto index : ptrs) {
                if (index >= regs.size()) throw std::runtime_error("invalid_agc_defaults");
                const uint64_t address = start + index * sizeof(agc7::Pair);
                std::memcpy(descriptor.data() + cursor, &address, sizeof(address));
                cursor += sizeof(address);
            }
            emit(start, std::span(reinterpret_cast<const uint8_t*>(regs.data()), regs.size_bytes()));
        }
        std::memcpy(descriptor.data(), &header, sizeof(header));
        emit(base, std::span<const uint8_t>(descriptor));
    }

public:
    static void map(cpu::Engine& engine) {
        Defaults::map(engine);
        for (bool internal : {false, true}) {
            visit(internal, [&](uint64_t start, std::span<const uint8_t> data) {
                const auto region = start & ~(page - 1);
                std::array<uint8_t, 1> byte{};
                for (size_t i = 0; i < page; i += 4096)
                    if (engine.memory().read(region + page + i, byte) != cpu::CopyResult::unmapped)
                        throw std::runtime_error("agc_defaults_guard_collision");
                engine.map(region, page, 4);
                engine.write(start, data);
            });
        }
    }

    uint32_t initialize(cpu::GuestMemory&, uint64_t, uint64_t version) {
        // The 0090 ABI ignores RDI. Keep the exact v13 version check.
        if (uint32_t(version) != 7) return original.initialize_legacy(version);
        if (!slot7) slot7 = original.initialized() ? 2 : 1;
        return 0;
    }

    uint64_t get(cpu::Engine& engine, uint64_t version, bool internal) const {
        if (uint32_t(version) == 7) version = 7;
        if (version != 7 && version != 13) throw std::runtime_error("unsupported_agc_version");
        if (!(version == 7 ? slot7 != 0 : original.initialized())) throw std::runtime_error("invalid_agc_setup");
        if (version == 13) return Defaults::get(engine, version, internal);
        visit(internal, [&](uint64_t start, std::span<const uint8_t> data) {
            std::array<uint8_t, page> actual;
            if (engine.memory().read(start, std::span(actual).first(data.size())) != cpu::CopyResult::ok ||
                std::memcmp(actual.data(), data.data(), data.size()))
                throw std::runtime_error("invalid_agc_defaults");
        });
        return internal ? internal_base : public_base;
    }

    bool initialized() const { return slot7 || original.initialized(); }

    // InitializeDefaultCxState assigns the first free instance once per version.
    std::array<uint32_t, 2> cx_versions() const {
        if (slot7 == 2) return {13, 7};
        if (slot7) return {7, original.initialized() ? 13u : 0u};
        return {original.initialized() ? 13u : 0u, 0};
    }

    uint32_t trinity(cpu::GuestMemory& memory, uint64_t output) const {
        if (!slot7) return original.trinity(memory, output);
        if (!output || memory.write(output, std::array<uint8_t, 1>{}) != cpu::CopyResult::ok)
            throw std::runtime_error("agc_mode_unwritable");
        return 0;
    }
};
}
