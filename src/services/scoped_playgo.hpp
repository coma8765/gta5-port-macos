#pragma once

#include "ps5/content.hpp"
#include "ps5/cpu.hpp"

#include <algorithm>
#include <bit>

namespace ps5::services {
// ps5rs 6122a08e data/stubs/by_library/libScePlayGo.txt.
inline constexpr std::array<std::string_view, 11> scoped_playgo_nids{
    "ts6GlZOKRrE", "M1Gma1ocrGE", "uWIYLFkkwqk", "v6EZ-YWRdMs", "-RJWNMK3fC8",
    "rvBSfTimejE", "4AAcTU9R3XM", "-Q1-u1a7p0g", "Nn7zKwnA5q0", "Uco1I0dlDi8", "MPe0EeBGM-E"
};

// AnyPS5 7251c7a8 core/libs/prx/libScePlayGo/Export.cpp, ReadPackageChunks,
// Chunks and IsKnownChunk. The session models an unpacked local install.
// Package metadata defines IDs, not ownership or proof of file integrity.
class ScopedPlayGo {
    const content::Tree& tree;
    uint32_t loads{}, speed = 2;
    bool ready{};
    static constexpr uint32_t bad_handle = 0x80b20009u, bad_pointer = 0x80b2000au,
                              bad_size = 0x80b2000bu, bad_chunk = 0x80b2000cu;

    struct Table {
        uint32_t count = 1000;
        bool packaged{}, scenario{};
        bool operator==(const Table&) const = default;
    } table;

    Table read_table() const {
        if (tree.stat("playgo-chunkdefs.xml")) throw std::runtime_error("unsupported_playgo_metadata");
        const auto sys = tree.stat("sce_sys");
        if (!sys) return {};
        if (!sys->directory) throw std::runtime_error("unsupported_playgo_metadata");
        uint64_t chunk_size{}, scenario_size{};
        bool auxiliary{};
        for (const auto& entry : tree.list("sce_sys")) {
            if (!entry.name.starts_with("playgo-")) continue;
            if (entry.directory || !entry.size) throw std::runtime_error("unsupported_playgo_metadata");
            if (entry.name == "playgo-chunk.dat" && !chunk_size) chunk_size = entry.size;
            else if (entry.name == "playgo-scenario.json" && !scenario_size) scenario_size = entry.size;
            else if (entry.name == "playgo-ficm.dat" || entry.name == "playgo-hash-table.dat") auxiliary = true;
            else throw std::runtime_error("unsupported_playgo_metadata");
        }
        if (auxiliary && !chunk_size) throw std::runtime_error("unsupported_playgo_metadata");
        Table result;
        uint16_t scenarios{};
        if (chunk_size) {
            // Only the header is needed: contiguous IDs [0, count). Avoid
            // allocating from an untrusted package file size or chunk count.
            const auto n = std::min<uint64_t>(chunk_size, 16);
            if (n < 12) throw std::runtime_error("invalid_playgo_metadata");
            const auto header = tree.read("sce_sys/playgo-chunk.dat", 0, n);
            if (header.size() != n) throw std::runtime_error("invalid_playgo_metadata");
            const std::string_view magic(reinterpret_cast<const char*>(header.data()), 4);
            result.count = header[10] | (uint32_t(header[11]) << 8);
            if ((magic != "plgx" && magic != "plgo") || !result.count)
                throw std::runtime_error("invalid_playgo_metadata");
            if (n == 16) scenarios = header[14] | (uint16_t(header[15]) << 8);
            result.packaged = true;
        }
        if (scenario_size) {
            if (scenario_size > (1u << 20)) throw std::runtime_error("invalid_playgo_metadata");
            const auto data = tree.read("sce_sys/playgo-scenario.json", 0, scenario_size);
            if (data.size() != scenario_size) throw std::runtime_error("invalid_playgo_metadata");
            content::validate_playgo_scenario(data, scenarios);
            result.scenario = true;
        }
        return result;
    }

    static uint32_t output(cpu::GuestMemory& memory, uint64_t address, std::span<const uint8_t> bytes) {
        if (!address || address > UINT64_MAX - (bytes.size() - 1) ||
            memory.write(address, bytes) != cpu::CopyResult::ok) return bad_pointer;
        return 0;
    }

public:
    template<class A> void checkpoint(A& ar) {
        ar(loads, speed, ready, table.count, table.packaged, table.scenario);
        // Never trust an archived chunk range without its source metadata.
        if (ar.loading() && (loads > INT32_MAX || (!loads && (ready || speed != 2)) ||
                             table != (loads ? read_table() : Table{})))
            throw std::runtime_error("checkpoint_playgo_metadata");
    }

    static constexpr uint16_t module_id = 131;
    explicit ScopedPlayGo(const content::Tree& source) : tree(source) {}

    uint32_t load(uint64_t id) {
        if (id != module_id) throw std::runtime_error("unsupported_sysmodule_id");
        if (!loads) table = read_table();
        if (loads == INT32_MAX) throw std::runtime_error("sysmodule_load_limit");
        ++loads;
        return 0;
    }

    uint32_t unload() {
        if (!loads) return 0x805a1001u;
        if (!--loads) { ready = false; speed = 2; table = {}; }
        return 0;
    }
    uint32_t load_count() const { return loads; }
    bool initialized() const { return ready; }
    uint32_t chunk_count() const { return table.count; }
    bool known_chunk(uint16_t id) const {
        if (id < table.count) return true;
        if (!table.packaged && table.scenario) throw std::runtime_error("unlisted_playgo_chunk");
        return false;
    }

    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        static_assert(std::endian::native == std::endian::little);
        if (!loads) throw std::runtime_error("playgo_module_not_loaded");
        const auto& [init, open, locus, eta, progress, get_speed, set_speed, prefetch, todo, close, terminate]
            = scoped_playgo_nids;
        if (std::ranges::find(scoped_playgo_nids, nid) == scoped_playgo_nids.end())
            throw std::runtime_error("unsupported_playgo_call");
        auto put = [&](uint64_t address, auto value) {
            return output(memory, address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
        };
        // The pinned Initialize checks only nullness. Open ignores its second
        // parameter and returns the fixed handle independently of initialization.
        if (nid == init) {
            if (!r.rdi) return bad_pointer;
            ready = true;
            return 0;
        }
        if (nid == terminate) {
            ready = false;
            return 0;
        }
        if (nid == open) return put(r.rdi, uint32_t{1});
        if (uint32_t(r.rdi) != 1) return bad_handle;
        if (nid == close) return 0;
        if (nid == get_speed) return put(r.rsi, speed);
        if (nid == set_speed) {
            speed = uint32_t(r.rsi);
            return 0;
        }
        if (nid == todo) return put(r.rcx, uint32_t{0});

        const auto count = uint32_t(r.rdx);
        if ((!r.rcx && nid != prefetch) || !r.rsi) return bad_pointer;
        if (!count || (nid == locus && count > 1000)) return bad_size;
        // Validate in guest order before writing any potentially aliased
        // output. Other operations may contain repeated IDs beyond 1000.
        for (uint32_t i = 0; i < count; ++i) {
            if (i == 65536) throw std::runtime_error("playgo_validation_limit");
            const uint64_t offset = 2ull * i;
            std::array<uint8_t, 2> bytes{};
            if (r.rsi > UINT64_MAX - 1 - offset ||
                memory.read(r.rsi + offset, bytes) != cpu::CopyResult::ok) return bad_pointer;
            if (!known_chunk(std::bit_cast<uint16_t>(bytes))) return bad_chunk;
        }
        if (nid == prefetch) return 0; // Already local, minimum locus ignored.
        if (nid == eta) return put(r.rcx, int64_t{0});
        if (nid == progress) return put(r.rcx, std::array<uint64_t, 2>{1, 1});
        std::array<uint8_t, 1000> loci{};
        std::fill_n(loci.begin(), count, uint8_t{3});
        return output(memory, r.rcx, std::span(loci).first(count));
    }
};
}
