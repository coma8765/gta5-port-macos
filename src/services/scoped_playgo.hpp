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

// AnyPS5 7251c7a8 core/libs/prx/libScePlayGo/Export.cpp, no-file case
// without environment overrides. The caller supplies the stable /app0 tree
// for the session. A missing or malformed metadata check must never grant
// local status to a package that actually carries PlayGo metadata.
class ScopedPlayGo {
    const content::Tree& tree;
    uint32_t loads{}, speed = 2;
    bool ready{};
    static constexpr uint32_t bad_handle = 0x80b20009u, bad_pointer = 0x80b2000au,
                              bad_size = 0x80b2000bu, bad_chunk = 0x80b2000cu;

    void require_no_metadata() const {
        if (tree.stat("playgo-chunkdefs.xml")) throw std::runtime_error("unsupported_playgo_metadata");
        if (auto sys = tree.stat("sce_sys")) {
            if (!sys->directory || std::ranges::any_of(tree.list("sce_sys"), [](const auto& entry) {
                    return entry.name.starts_with("playgo-");
                })) throw std::runtime_error("unsupported_playgo_metadata");
        }
    }

    static uint32_t output(cpu::GuestMemory& memory, uint64_t address, std::span<const uint8_t> bytes) {
        if (!address || address > UINT64_MAX - (bytes.size() - 1) ||
            memory.write(address, bytes) != cpu::CopyResult::ok) return bad_pointer;
        return 0;
    }

public:
    template<class A> void checkpoint(A& ar) { ar(loads, speed, ready); }

    static constexpr uint16_t module_id = 131;
    explicit ScopedPlayGo(const content::Tree& source) : tree(source) {}

    uint32_t load(uint64_t id) {
        if (id != module_id) throw std::runtime_error("unsupported_sysmodule_id");
        if (!loads) require_no_metadata();
        if (loads == INT32_MAX) throw std::runtime_error("sysmodule_load_limit");
        ++loads;
        return 0;
    }

    uint32_t unload() {
        if (!loads) return 0x805a1001u;
        if (!--loads) { ready = false; speed = 2; }
        return 0;
    }
    uint32_t load_count() const { return loads; }
    bool initialized() const { return ready; }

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
            if (std::bit_cast<uint16_t>(bytes) >= 1000) return bad_chunk;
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
